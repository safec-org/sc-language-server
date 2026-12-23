#include "Analysis.h"
#include "Index.h"
#include "safec/Diagnostic.h"
#include "safec/Preprocessor.h"
#include "safec/Lexer.h"
#include "safec/Parser.h"
#include "safec/Sema.h"
#include "safec/ConstEval.h"
#include "safec/AST.h"
#include "safec/Type.h"
#include "ScxTranspiler.h"
#include "CHeaderBridge.h"
#include <sstream>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace lsp {

// ── SafeC keyword list (for completion) ─────────────────────────────────────
static const char *kKeywords[] = {
    // C keywords
    "auto", "break", "case", "char", "const", "continue", "default", "do",
    "double", "else", "enum", "extern", "float", "for", "goto", "if",
    "inline", "int", "long", "register", "restrict", "return", "short",
    "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
    "unsigned", "void", "volatile", "while", "bool", "true", "false", "null",
    // SafeC extension keywords
    "region", "unsafe", "consteval", "constinit", "generic", "static_assert",
    "self", "operator", "new", "arena_reset", "arena_destroy", "arena_mark",
    "arena_free_to", "tuple", "namespace",
    "spawn", "join", "defer", "errdefer", "match", "packed", "try",
    "must_use", "fn", "alignof", "typeof", "fieldcount",
    "trait", "fn_eval",
    // Nullable-pointer / nullable-reference / optional (?T) vocabulary:
    // 'some'/'none' are match-pattern identifiers (not general-expression
    // constructors — see reference/types.md), and is_null()/is_none() are
    // the safe presence checks required (alongside match/.default(...) or
    // an explicit 'unsafe' block) before reading one of these types. None
    // of these are reserved words in the grammar — they're resolved
    // contextually by Sema against the receiver's type — but are listed
    // here so they still surface in completion.
    "is_null", "is_none", "some", "none",
    // Ownership (Drop) and thread-safety (Send/Sync) vocabulary, all
    // contextual: 'R m() consume;' methods, drop(x) / forget(x) /
    // needs_drop(T), 'unsafe impl Send + Sync;' and 'impl !Send;' markers
    // in a struct body, and the marker traits themselves.
    "consume", "drop", "forget", "needs_drop", "impl", "Send", "Sync",
    // C11 (superset completeness)
    "_Generic",
    // Bare-metal / effect system keywords
    "naked", "interrupt", "section", "noreturn", "asm", "pure",
    "atomic", "newtype", "align", "thread_local",
    "__stdcall", "__cdecl", "__fastcall",
    // Types — sized aliases keep the '_t' suffix (see
    // Sema::registerBuiltinTypes in the compiler): there is no bare
    // 'int32'/'uint32'/etc. type, and no 'float32'/'float64' at all (use
    // 'float'/'double', already listed above under C keywords).
    "int8_t", "int16_t", "int32_t", "int64_t",
    "uint8_t", "uint16_t", "uint32_t", "uint64_t",
    // vec<T,N> — native SIMD vector type (contextual, parsed like a
    // generic type name rather than a reserved word, but listed here so
    // it still shows up in completion)
    "vec",
    // Alternate spellings
    "_Thread_local", "__thread",
    // Region qualifiers (contextual)
    "stack", "heap", "arena", "capacity",
    // Built-in functions
    "volatile_load", "volatile_store",
    "atomic_load", "atomic_store", "atomic_fetch_add", "atomic_fetch_sub",
    "atomic_fetch_and", "atomic_fetch_or", "atomic_fetch_xor",
    "atomic_exchange", "atomic_cas", "atomic_compare_exchange_strong",
    "atomic_fence",
    "chan_create", "chan_send", "chan_recv", "chan_close",
    "spawn_scoped",
    // malloc_defer(n) isn't a real callable (no declared symbol anywhere —
    // it's pure parser sugar recognized only as a var-decl initializer,
    // expanding to alloc(n) + an injected 'defer dealloc(...)' at parse
    // time), so it never surfaces via the live Sema-symbol completion path
    // the way a real function would; listed here so it still autocompletes.
    "malloc_defer",
    // GCC/Clang-style bit-manipulation built-ins
    "__builtin_popcount", "__builtin_popcountll",
    "__builtin_clz", "__builtin_clzll",
    "__builtin_ctz", "__builtin_ctzll",
    "__builtin_bswap32", "__builtin_bswap64",
    // Floating-point built-ins (float, double, vec<float/double, N>)
    "__builtin_fmuladd", "__builtin_sqrt",
    // ARM Cortex-M4/M7 DSP-extension built-ins (ARM target only)
    "__arm_dsp_qadd", "__arm_dsp_qsub",
    "__arm_dsp_qadd16", "__arm_dsp_qadd8", "__arm_dsp_qsub16", "__arm_dsp_qsub8",
    "__arm_dsp_sadd16", "__arm_dsp_sadd8", "__arm_dsp_ssub16", "__arm_dsp_ssub8",
    "__arm_dsp_uqadd16", "__arm_dsp_uqadd8", "__arm_dsp_uqsub16", "__arm_dsp_uqsub8",
    "__arm_dsp_smlad", "__arm_dsp_smladx", "__arm_dsp_smlsd", "__arm_dsp_smlsdx",
    "__arm_dsp_smuad", "__arm_dsp_smuadx", "__arm_dsp_smusd", "__arm_dsp_smusdx",
    "__arm_dsp_usad8", "__arm_dsp_usada8",
    "__arm_dsp_ssat", "__arm_dsp_usat", "__arm_dsp_ssat16", "__arm_dsp_usat16",
    "__arm_dsp_sxtab16", "__arm_dsp_uxtab16",
    // Compound keywords
    "if const", nullptr
};

// ── wordAt ────────────────────────────────────────────────────────────────────
std::string wordAt(const std::string &source, int line, int col) {
    // Split into lines (0-based)
    size_t lineStart = 0;
    int    curLine   = 0;
    while (curLine < line) {
        size_t nl = source.find('\n', lineStart);
        if (nl == std::string::npos) return "";
        lineStart = nl + 1;
        ++curLine;
    }
    // Find end of line
    size_t lineEnd = source.find('\n', lineStart);
    if (lineEnd == std::string::npos) lineEnd = source.size();

    std::string lineStr = source.substr(lineStart, lineEnd - lineStart);
    if (col < 0 || col >= (int)lineStr.size()) return "";

    // Scan back to start of identifier
    int start = col;
    while (start > 0 && (std::isalnum((unsigned char)lineStr[start - 1]) ||
                          lineStr[start - 1] == '_'))
        --start;
    // Scan forward to end of identifier
    int end = col;
    while (end < (int)lineStr.size() && (std::isalnum((unsigned char)lineStr[end]) ||
                                          lineStr[end] == '_'))
        ++end;

    if (start == end) return "";
    return lineStr.substr(start, end - start);
}

// Extract a simple filename from a uri (strip directory + "file://").
static std::string deriveFilename(const std::string &uri) {
    std::string filename = uri;
    auto slash = uri.rfind('/');
    if (slash != std::string::npos) filename = uri.substr(slash + 1);
    if (filename.rfind("file://", 0) == 0) filename = filename.substr(7);
    return filename;
}

// The name as written in source: Sema mangles 'namespace std { f }' to
// "std_f" and a method 'Vec::push' to "Vec_push"; strip those prefixes so
// hover/completion/definition match what the user typed.
std::string sourceName(const safec::FunctionDecl &fn) {
    std::string n = fn.name;
    auto strip = [&](const std::string &prefix) {
        if (!prefix.empty() && n.size() > prefix.size() + 1 &&
            n.compare(0, prefix.size(), prefix) == 0 && n[prefix.size()] == '_')
            n = n.substr(prefix.size() + 1);
    };
    std::string ns = fn.namespaceName;   // "a::b" mangles to "a_b"
    for (size_t p; (p = ns.find("::")) != std::string::npos;) ns.replace(p, 2, "_");
    strip(ns);
    strip(fn.methodOwner);
    return n;
}

// Type::str() for display: like the compiler's, but keeps a generic
// struct's type arguments ("Vec<T>", not "Vec"), which the compiler's own
// str() leaves off because it doubles as a mangling key.
std::string displayType(const safec::TypePtr &t) {
    if (!t) return "?";
    switch (t->kind) {
    case safec::TypeKind::Struct: {
        auto &st = static_cast<const safec::StructType &>(*t);
        if (st.typeArgs.empty()) return t->str();
        std::string s = "struct " + st.name + "<";
        for (size_t i = 0; i < st.typeArgs.size(); ++i)
            s += (i ? ", " : "") + displayType(st.typeArgs[i]);
        return s + ">";
    }
    case safec::TypeKind::Reference: {
        auto &rt = static_cast<const safec::ReferenceType &>(*t);
        if (rt.base && rt.base->kind == safec::TypeKind::Function) {
            // 'fn R(Args)' / '?fn R(Args)': how the source spells a
            // function reference (a '&static const' function underneath).
            auto &ft = static_cast<const safec::FunctionType &>(*rt.base);
            std::string s = std::string(rt.nullable ? "?fn " : "fn ") + displayType(ft.returnType) + "(";
            for (size_t i = 0; i < ft.paramTypes.size(); ++i)
                s += (i ? ", " : "") + displayType(ft.paramTypes[i]);
            if (ft.variadic) s += ft.paramTypes.empty() ? "..." : ", ...";
            return s + ")";
        }
        std::string s = rt.nullable ? "?&" : "&";
        if (rt.region == safec::Region::Arena) s += "arena<" + rt.arenaName + "> ";
        else if (rt.region != safec::Region::Extern) s += safec::regionName(rt.region) + " ";
        if (!rt.mut) s += "const ";
        if (rt.pointeeVolatile) s += "volatile ";
        return s + displayType(rt.base);
    }
    case safec::TypeKind::Slice: {
        auto &sl = static_cast<const safec::SliceType &>(*t);
        return (sl.constElem ? "[]const " : "[]") + displayType(sl.element);
    }
    case safec::TypeKind::Optional:
        return "?" + displayType(static_cast<const safec::OptionalType &>(*t).inner);
    case safec::TypeKind::Pointer: {
        auto &pt = static_cast<const safec::PointerType &>(*t);
        return std::string(pt.isConst ? "const " : "") + (pt.pointeeVolatile ? "volatile " : "") +
               displayType(pt.base) + "*";
    }
    default:
        return t->str();
    }
}

std::string genericPrefix(const std::vector<safec::GenericParam> &gp) {
    if (gp.empty()) return "";
    std::string s = "generic<";
    for (size_t i = 0; i < gp.size(); ++i) {
        s += (i ? ", " : "") + gp[i].name;
        for (size_t k = 0; k < gp[i].constraints.size(); ++k)
            s += (k ? " + " : ": ") + gp[i].constraints[k];
    }
    return s + "> ";
}

// e.g. "generic<T> struct Vec<T> std::vec_with_cap(unsigned long cap)".
// 'params' receives where each parameter is in it.
std::string signature(const safec::FunctionDecl &fn, std::vector<std::pair<int, int>> *params) {
    std::string sig = genericPrefix(fn.genericParams);
    sig += (fn.returnType ? displayType(fn.returnType) : std::string("void")) + " ";
    if (!fn.namespaceName.empty()) sig += fn.namespaceName + "::";
    if (!fn.methodOwner.empty()) sig += fn.methodOwner + "::";
    sig += sourceName(fn) + "(";
    bool first = true;
    for (const auto &p : fn.params) {
        if (p.name == "self") continue;   // implicit method receiver
        if (!first) sig += ", ";
        first = false;
        int start = (int)sig.size();
        sig += displayType(p.type);
        if (!p.name.empty()) sig += " " + p.name;
        if (params) params->push_back({start, (int)sig.size()});
    }
    if (fn.isVariadic) sig += first ? "..." : ", ...";
    sig += ")";
    if (fn.isConstMethod) sig += " const";
    if (fn.isConsume && sourceName(fn) != "drop") sig += " consume";
    return sig;
}

// e.g. "generic<T> struct Vec<T>", plus its Send/Sync markers.
std::string structSignature(const safec::StructDecl &sd) {
    std::string s = genericPrefix(sd.genericParams) + (sd.isUnion ? "union " : "struct ") + sd.name;
    if (!sd.genericParams.empty()) {
        s += "<";
        for (size_t i = 0; i < sd.genericParams.size(); ++i)
            s += (i ? ", " : "") + sd.genericParams[i].name;
        s += ">";
    }
    for (const auto &m : sd.threadMarkers)
        s += m[0] == '!' ? "\n    impl " + m + ";" : "\n    unsafe impl " + m + ";";
    return s;
}

// ── analyze ───────────────────────────────────────────────────────────────────
// A location belongs to the open document when the line markers left it
// on the document's own file; anything else came from an #include'd file.
static bool inThisFile(const safec::SourceLocation &loc, const std::vector<std::string> &names) {
    return !loc.file || std::find(names.begin(), names.end(), loc.file) != names.end();
}

std::string fileUri(const std::string &path) {
    if (path.rfind("file://", 0) == 0) return path;
    // ('#include "../x.h"' is found as "<dir>/../x.h")
    return "file://" + std::filesystem::path(path).lexically_normal().generic_string();
}

// The name the document is preprocessed and lexed under: its full path, so
// a quoted '#include "x.h"' is found next to it as safec finds it. Interned
// for the process lifetime because SourceLocation keeps a raw pointer to
// it (Sema/MemoryFlow diagnostics, the kept TU).
static const std::string &internFilename(const std::string &uri) {
    static std::set<std::string> names;
    std::string name = uri.rfind("file://", 0) == 0 ? uriToPath(uri) : deriveFilename(uri);
    return *names.insert(name).first;
}

// The end column (0-based, exclusive) of the token starting at 'col' on
// 'line' of 'source': an identifier/number spans its characters, anything
// else one character.
static int tokenEnd(const std::string &source, int line, int col) {
    size_t pos = 0;
    for (int l = 0; l < line; ++l) {
        pos = source.find('\n', pos);
        if (pos == std::string::npos) return col + 1;
        ++pos;
    }
    size_t eol = source.find('\n', pos);
    if (eol == std::string::npos) eol = source.size();
    size_t i = pos + (size_t)col;
    if (i >= eol) return col + 1;
    auto word = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
    if (!word(source[i])) return col + 1;
    size_t j = i;
    while (j < eol && word(source[j])) ++j;
    return col + (int)(j - i);
}

// ── Frontend ──────────────────────────────────────────────────────────────────
// One run of the compiler's frontend over a document's text.
struct Frontend {
    explicit Frontend(const std::string &name) : filename(name), diag(name.c_str()) {
        diag.setSilent(true); // suppress stderr during IDE analysis
    }

    const std::string &filename;                  // interned
    std::vector<std::string> fileNames;           // the names the document goes by in locations
    safec::DiagEngine diag;
    std::unique_ptr<safec::Preprocessor> pp;
    const char *ppNamePtr = nullptr;
    size_t ppDiagCount = 0;                       // the first this many diagnostics are the preprocessor's
    std::vector<safec::Token> tokens;
    std::unique_ptr<safec::TranslationUnit> tu;   // null unless everything up to Sema succeeded

    bool parse(const std::string &source, const AnalysisOptions &opts);
};

// Everything before Sema; false (and no 'tu') on any error.
bool Frontend::parse(const std::string &source, const AnalysisOptions &opts) {
    // ── Preprocessor ──────────────────────────────────────────────────────────
    // Same settings the safec driver derives from its command line (see
    // ProjectConfig.h). C headers (<stdio.h>, <math.h>: libc's, since only
    // std's parent directory is on the include path) are imported the way
    // safec imports them, by asking safec (CHeaderBridge.h; cached).
    configureCHeaderImport(findSafec(), opts.target);
    safec::PreprocOptions popts;
    popts.importCHeaders = true;
    popts.includePaths   = opts.includeDirs;
    popts.compatMode     = opts.compat;
    popts.freestanding   = opts.freestanding;
    for (const auto &d : opts.defines) popts.cmdlineDefs[d.first] = d.second;

    // The preprocessor's diagnostics inside an #include'd file point at
    // that file's name in a string that is gone once the include has been
    // processed (Preprocessor::handleInclude's local 'path'); only the
    // document's own name — the preprocessor's 'filename_', which it takes
    // over (moves) from the string passed in here — stays valid. So its
    // address is noted to tell the two apart without reading freed memory.
    // A heap-allocated string keeps its buffer across a move; one short
    // enough for the small-string optimization is padded with "./" (and,
    // as the line markers after an #include repeat it, both spellings are
    // the document: 'fileNames').
    std::string ppName = filename;
    if (ppName.size() < 32) {
        auto slash = ppName.find_last_of("/\\");
        std::string dir = slash == std::string::npos ? "" : ppName.substr(0, slash + 1);
        std::string base = slash == std::string::npos ? ppName : ppName.substr(slash + 1);
        while (dir.size() + base.size() < 32) dir += "./";
        ppName = dir + base;
    }
    fileNames = {filename, ppName};
    ppNamePtr = ppName.data();
    pp = std::make_unique<safec::Preprocessor>(source, std::move(ppName), diag, popts);
    std::string preprocessed = pp->process();
    ppDiagCount = diag.diagnostics().size();
    if (diag.hasErrors()) return false;

    // ── Lexer, Parser ─────────────────────────────────────────────────────────
    safec::Lexer lexer(preprocessed, filename.c_str(), diag);
    tokens = lexer.lexAll();
    if (diag.hasErrors()) return false;
    safec::Parser parser(tokens, diag);
    auto parsed = parser.parseTranslationUnit();
    if (!parsed || diag.hasErrors()) return false;

    // ── Array sizes (const/consteval), as the driver does before Sema ─────────
    safec::ConstEvalEngine arraySizeCE(*parsed, diag);
    if (!arraySizeCE.resolveArraySizes() || diag.hasErrors()) return false;
    tu = std::move(parsed);
    return true;
}

// ── Recovery ──────────────────────────────────────────────────────────────────
// The parser gives no usable tree for a file with a syntax error, and a file
// being edited has one most of the time. What can be told about the rest of
// it comes from a copy with the declarations at fault blanked out (a
// function's body, so it stays declared; anything else whole).
struct Chunk { size_t first, last; bool unclosed; };   // raw tokens of one top-level declaration

// Tracks open brackets through code that may not balance: a '}' ends
// whatever was left open inside its '{', and a closer with nothing to close
// is ignored (false).
static bool closeBracket(std::string &open, char c) {
    char o = c == ')' ? '(' : c == ']' ? '[' : '{';
    size_t at = c == '}' ? open.rfind(o) : open.empty() || open.back() != o ? std::string::npos : open.size() - 1;
    if (at == std::string::npos) return false;
    open.resize(at);
    return true;
}

// Splits the document at its top-level declarations. 'byColumn': a '}' in
// column 0 closes everything, and an unclosed '{' ends where a line starting
// there after a finished statement or block looks like the next declaration.
// 'balanced': every '{' had its '}'.
static std::vector<Chunk> splitTopLevel(const std::vector<RawToken> &t, bool byColumn, bool &balanced) {
    std::vector<Chunk> out;
    std::string open;       // the brackets open at this point
    bool in = false;        // in a declaration, starting at 'first'
    size_t first = 0, prev = 0;
    int namespaces = 0;     // open ones
    auto close = [&](size_t last, bool unclosed = false) {
        out.push_back({first, last, unclosed});
        in = false;
        open.clear();
    };
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i].directive) continue;
        if (byColumn && in && !open.empty() && t[i].kind == RawToken::Word && t[i].col == 0 &&
            (t[prev].text == ";" || t[prev].text == "}"))
            close(prev, true);
        if (!in) { first = i; in = true; }
        const std::string &x = t[i].text;
        prev = i;
        if (x == "(" || x == "[" || x == "{") {
            open += x;
            // A namespace's contents are top-level too.
            if (open == "{" && t[first].text == "namespace") { ++namespaces; close(i); }
        } else if (x == ")" || x == "]") {
            closeBracket(open, x[0]);
        } else if (x == "}") {
            if (byColumn && t[i].col == 0 && std::count(open.begin(), open.end(), '{') > 1) {
                close(i, true);
                continue;
            }
            bool stray = !closeBracket(open, '}');
            if (stray) --namespaces;
            if (!open.empty()) continue;
            size_t n = i + 1;
            while (n < t.size() && t[n].directive) ++n;
            bool more = n < t.size() && (t[n].text == ";" || (t[n].line == t[i].line && t[first].text == "typedef"));
            if (stray || !more) close(i);
        } else if (x == ";" && open.empty()) {
            close(i);
        }
    }
    balanced = open.empty() && namespaces == 0;
    if (in) close(prev, !open.empty());
    return out;
}

static std::vector<Chunk> topLevelChunks(const std::vector<RawToken> &t) {
    // Columns are a guess, only made when the braces don't add up.
    bool balanced = true;
    auto out = splitTopLevel(t, false, balanced);
    return balanced ? out : splitTopLevel(t, true, balanced);
}

// Blanks what 'fe' failed on in 'source' ("" if there is nothing to blame
// it on), and notes where. 'lastErr' is the error the round before blamed.
static std::string blankErrors(const std::string &source, const Frontend &fe, std::vector<Range> &blanked,
                               Position &lastErr) {
    auto t = lexRaw(source);
    auto chunks = topLevelChunks(t);
    std::string out = source;
    bool changed = false;
    auto blankTokens = [&](size_t from, size_t to) {   // [from, to]
        for (size_t i = from; i <= to; ++i) {
            if (t[i].directive) continue;
            size_t end = i + 1 < t.size() ? t[i + 1].offset : source.size();
            for (size_t k = t[i].offset; k < end && source[k] != '\n'; ++k) {
                if (source[k] == '/' && k + 1 < end && (source[k + 1] == '/' || source[k + 1] == '*')) break;
                if (out[k] != ' ') { out[k] = ' '; changed = true; }
            }
        }
        blanked.push_back({{t[from].line, t[from].col},
                           {t[to].line, t[to].col + (int)std::max<size_t>(1, t[to].text.size())}});
    };
    // A function keeps its signature.
    auto blankChunk = [&](const Chunk &c) {
        size_t body = c.first;
        bool fn = false;
        for (; body <= c.last && t[body].text != "{"; ++body)
            fn = t[body].text == ")" || (fn && t[body].kind == RawToken::Word);
        if (!fn || body > c.last) { blankTokens(c.first, c.last); return; }
        blankTokens(body, c.last);
        out[t[body].offset] = ';';
    };
    // An unclosed brace is reported wherever the file stops making sense.
    for (const auto &c : chunks)
        if (c.unclosed) { blankChunk(c); return changed ? out : ""; }

    const auto &all = fe.diag.diagnostics();
    for (size_t di = 0; di < all.size(); ++di) {
        const auto &d = all[di];
        if (d.level != safec::DiagLevel::Error && d.level != safec::DiagLevel::Fatal) continue;
        if (di < fe.ppDiagCount && d.loc.file && d.loc.file != fe.ppNamePtr) continue;
        if (!(d.loc.file == fe.ppNamePtr || inThisFile(d.loc, fe.fileNames))) continue;
        Position err{(int)d.loc.line - 1, (int)d.loc.col - 1};
        // A directive that failed (an #include that isn't there): that line.
        size_t dir = 0;
        while (dir < t.size() && !(t[dir].line == err.line && t[dir].directive)) ++dir;
        if (dir + 1 < t.size() && t[dir + 1].text != "include" && t[dir + 1].text != "define") dir = t.size();
        if (dir < t.size()) {
            size_t eol = std::min(source.find('\n', t[dir].offset), source.size());
            std::fill(out.begin() + t[dir].offset, out.begin() + eol, ' ');
            return out;
        }
        // Otherwise the declaration it is in, or the last one before it. An
        // error on a declaration's first token is most often about the end
        // of the one before ('struct S { ... }' without its ';').
        for (size_t c = chunks.size(); c-- > 0;) {
            const RawToken &a = t[chunks[c].first];
            if (a.line > err.line || (a.line == err.line && a.col > err.character)) continue;
            bool again = lastErr.line == err.line && lastErr.character == err.character;
            if (a.line == err.line && a.col == err.character && c > 0 && !again) --c;
            blankChunk(chunks[c]);
            break;
        }
        lastErr = err;
        return changed ? out : "";
    }
    return "";
}

// parse(), giving up on up to 'rounds' declarations for the rest's sake.
// Null if even that doesn't parse.
static std::unique_ptr<Frontend> parseRecovering(const std::string &filename, std::string text,
                                                 const AnalysisOptions &opts, int rounds,
                                                 std::vector<Range> &blanked) {
    Position lastErr{-1, -1};
    for (;; --rounds) {
        auto fe = std::make_unique<Frontend>(filename);
        if (fe->parse(text, opts)) return fe;
        if (rounds == 0) return nullptr;
        text = blankErrors(text, *fe, blanked, lastErr);
        if (text.empty()) return nullptr;
    }
}

// ── Symbols ───────────────────────────────────────────────────────────────────
// Type-checks what parse() produced and indexes its names. 'source' is the
// document as typed.
static std::shared_ptr<Index> checkAndIndex(Frontend &fe, const std::string &uri, const std::string &source,
                                            const AnalysisOptions &opts) {
    safec::Sema sema(*fe.tu, fe.diag);
    sema.setFreestanding(opts.freestanding);
    sema.setPointerBits(opts.pointerBits);
    for (const auto &n : opts.provides) sema.addProvidedFunction(n);
    sema.run(); // errors recorded but don't abort

    IndexInput in;
    in.uri       = uri;
    in.source    = &source;
    in.fileNames = fe.fileNames;
    in.tokens    = &fe.tokens;
    in.tu        = fe.tu.get();
    in.displayInstance = [&](const safec::TypePtr &t) { return sema.displayType(t); };
    for (const auto &m : fe.pp->macros()) in.macros[m.first] = {m.second.params, m.second.body};
    return std::make_shared<Index>(buildIndex(in));
}

static void describe(Frontend &fe, const std::string &uri, const std::string &source,
                     const AnalysisOptions &opts, AnalysisResult &result) {
    result.index = checkAndIndex(fe, uri, source, opts);

    for (auto &declPtr : fe.tu->decls) {
        if (!declPtr) continue;
        safec::Decl *d = declPtr.get();

        SymbolInfo sym;
        sym.name   = d->name;
        // A declaration from an #include'd header points at that header.
        sym.docUri = inThisFile(d->loc, fe.fileNames) ? uri : fileUri(d->loc.file);
        // Convert 1-based SafeC loc → 0-based LSP position
        sym.pos.line      = std::max(0, static_cast<int>(d->loc.line) - 1);
        sym.pos.character = std::max(0, static_cast<int>(d->loc.col) - 1);
        sym.nameRange = sym.range = {sym.pos, sym.pos};
        auto place = result.index->places.find(d);
        if (place != result.index->places.end()) {
            sym.nameRange = place->second.name;
            sym.range     = place->second.full;
        }

        switch (d->kind) {
        case safec::DeclKind::Function: {
            auto *fn = static_cast<safec::FunctionDecl *>(d);
            sym.kind = SymKind::Function;
    // Skip monomorphized generics (mangled names with __)
            if (fn->name.size() >= 2 && fn->name[0] == '_' && fn->name[1] == '_')
                continue;
            sym.name    = sourceName(*fn);
            sym.typeStr = signature(*fn);
            if (fn->isMethod) {
                sym.kind  = SymKind::Method;
                sym.owner = fn->methodOwner;
            }
            sym.hasBody = fn->body != nullptr;
            break;
        }
        case safec::DeclKind::Struct:
            sym.kind    = SymKind::Struct;
            sym.typeStr = structSignature(*static_cast<safec::StructDecl *>(d));
            break;
        case safec::DeclKind::Enum:
            sym.kind    = SymKind::Enum;
            sym.typeStr = "enum " + d->name;
            break;
        case safec::DeclKind::GlobalVar: {
            auto *gv = static_cast<safec::GlobalVarDecl *>(d);
            sym.kind    = SymKind::GlobalVar;
            sym.typeStr = std::string(gv->isVolatile ? "volatile " : "") +
                          displayType(gv->type) + " " + d->name;
            break;
        }
        case safec::DeclKind::TypeAlias:
            sym.kind    = SymKind::TypeAlias;
            sym.typeStr = "typedef " + d->name;
            break;
        case safec::DeclKind::Newtype:
            sym.kind    = SymKind::Newtype;
            sym.typeStr = "newtype " + d->name;
            break;
        case safec::DeclKind::Region:
            sym.kind    = SymKind::Region;
            sym.typeStr = "region " + d->name;
            break;
        default:
            continue; // skip StaticAssert
        }
        if (!sym.name.empty())
            result.symbols.push_back(std::move(sym));
    }

    result.tu = std::shared_ptr<safec::TranslationUnit>(fe.tu.release());
}

// ── analyze ───────────────────────────────────────────────────────────────────
AnalysisResult analyze(const std::string &uri,
                       const std::string &source,
                       const AnalysisOptions &opts) {
    AnalysisResult result;
    result.uri  = uri;
    result.opts = opts;

    Frontend fe(internFilename(uri));
    if (fe.parse(source, opts)) {
        describe(fe, uri, source, opts, result);
    } else {
        std::vector<Range> blanked;
        if (auto rest = parseRecovering(fe.filename, source, opts, 8, blanked)) {
            describe(*rest, uri, source, opts, result);
            result.index->partial = true;
            result.index->blanked = std::move(blanked);
        }
    }

    const auto &diag = fe.diag;
    const size_t ppDiagCount = fe.ppDiagCount;
    const char *ppNamePtr = fe.ppNamePtr;
    // ── Convert DiagEngine diagnostics → LSP Diagnostics ──────────────────────
    // A note ("'b' declared here", "'b' was dropped here") explains the
    // error or warning before it: it becomes that diagnostic's
    // relatedInformation, and also a Hint at its own place pointing back.
    const auto &all = diag.diagnostics();
    int primary = -1;   // index in result.diagnostics of the last error/warning
    Location primaryLoc;
    for (size_t i = 0; i < all.size(); ++i) {
        // A mistake in a big table can give an error per element; nobody
        // reads past the first of them.
        if (result.diagnostics.size() >= 1000) break;
        const auto &d = all[i];
        // loc is 1-based; LSP wants 0-based
        int ln  = static_cast<int>(d.loc.line) - 1;
        int col = static_cast<int>(d.loc.col)  - 1;
        if (ln  < 0) ln  = 0;
        if (col < 0) col = 0;

        // Where it is: this document, a named header, or (a preprocessor
        // diagnostic in an #include'd file, see above) an unnamed one.
        bool here, named = true;
        if (i < ppDiagCount && d.loc.file && d.loc.file != ppNamePtr) {
            here = false;
            named = false;
        } else {
            here = d.loc.file == ppNamePtr || inThisFile(d.loc, fe.fileNames);
        }

        // Its real place (for relatedInformation), and where it is shown:
        // one raised inside an #include'd header goes at the top of this
        // document, naming the header, since the header's line numbers
        // mean nothing here.
        Location real;
        Range top{{0, 0}, {0, 1}};
        std::string message = d.message;
        if (here) {
            real = {uri, {{ln, col}, {ln, tokenEnd(source, ln, col)}}};
        } else if (named) {
            real = {fileUri(d.loc.file), {{ln, col}, {ln, col + 1}}};
            message = std::string("in ") + d.loc.file + ":" + std::to_string(d.loc.line) + ": " + d.message;
        } else {
            real = {uri, top};
            message = "in an #include'd file, line " + std::to_string(d.loc.line) + ": " + d.message;
        }

        Diagnostic lspD;
        lspD.range   = here ? real.range : top;
        lspD.message = message;
        switch (d.level) {
        case safec::DiagLevel::Note:
            lspD.severity = DiagnosticSeverity::Information; break;
        case safec::DiagLevel::Warning:
            lspD.severity = DiagnosticSeverity::Warning; break;
        case safec::DiagLevel::Error:
        case safec::DiagLevel::Fatal:
            lspD.severity = DiagnosticSeverity::Error; break;
        }

        if (d.level == safec::DiagLevel::Note && primary >= 0) {
            Diagnostic &p = result.diagnostics[primary];
            p.related.push_back({real, d.message});
            if (!here) continue;   // a note inside a header: related info only
            lspD.severity = DiagnosticSeverity::Hint;
            lspD.related.push_back({primaryLoc, p.message});
        } else if (d.level != safec::DiagLevel::Note) {
            primary    = static_cast<int>(result.diagnostics.size());
            primaryLoc = real;
            if (!here && named) lspD.related.push_back({real, d.message});   // jump to the header
        }
        result.diagnostics.push_back(std::move(lspD));
    }

    return result;
}

// ── analyzeScx ────────────────────────────────────────────────────────────────
AnalysisResult analyzeScx(const std::string &uri,
                          const std::string &scxSource,
                          const AnalysisOptions &opts) {
    std::string filename = deriveFilename(uri);

    std::vector<int> lineMap; // ScxTranspiler's map: un-flattened generated
                              // line (pre-#include-expansion) -> orig .scx line
    std::string generated;
    try {
        generated = safeguard::transpileScx(scxSource, filename, &lineMap);
    } catch (std::exception &e) {
        // Malformed markup — the transpiler's own message is
        // "<filename>:<line>: scx: <detail>"; pull the line back out so
        // this still lands as a positioned diagnostic instead of a
        // generic line-1 error.
        AnalysisResult result;
        std::string msg = e.what();
        int errLine = 1;
        std::string prefix = filename + ":";
        if (msg.rfind(prefix, 0) == 0) {
            size_t p = prefix.size();
            size_t q = msg.find(':', p);
            if (q != std::string::npos) {
                try { errLine = std::stoi(msg.substr(p, q - p)); } catch (...) {}
            }
        }
        Diagnostic d;
        d.range    = Range::point(errLine > 0 ? errLine - 1 : 0, 0);
        d.message  = msg;
        d.severity = DiagnosticSeverity::Error;
        d.source   = "scx";
        result.diagnostics.push_back(std::move(d));
        return result;
    }

    // The preprocessor's line markers keep positions after an '#include' in
    // terms of 'generated' itself, however much the include expands to, so
    // only the transpiler's own shift is left to undo: lineMap[genLine]
    // (1-indexed) -> original .scx line (1-indexed; see ScxTranspiler.h).
    // Out-of-range clamps to the map's last entry rather than crashing.
    AnalysisResult result = analyze(uri, generated, opts);
    result.transpiled = true;
    auto remapLine = [&](int line0) {
        int genLine1 = line0 + 1;
        if (genLine1 >= 1 && genLine1 < static_cast<int>(lineMap.size()))
            return std::max(0, lineMap[genLine1] - 1);
        return std::max(0, (lineMap.size() > 1 ? lineMap.back() : genLine1) - 1);
    };
    for (auto &d : result.diagnostics) {
        d.range.start.line = remapLine(d.range.start.line);
        d.range.end.line   = remapLine(d.range.end.line);
        d.source = "scx";
        for (auto &r : d.related) {
            if (r.location.uri != uri) continue;
            r.location.range.start.line = remapLine(r.location.range.start.line);
            r.location.range.end.line   = remapLine(r.location.range.end.line);
        }
    }
    for (auto &s : result.symbols) {
        if (s.docUri != uri) continue;
        for (Position *p : {&s.pos, &s.nameRange.start, &s.nameRange.end, &s.range.start, &s.range.end})
            p->line = remapLine(p->line);
    }
    if (result.index) {
        // A name is only where its line says it is if the transpiler copied
        // that line as it was.
        auto lines = [](const std::string &text) {
            std::vector<std::string> out;
            std::istringstream in(text);
            for (std::string l; std::getline(in, l);) out.push_back(l);
            return out;
        };
        auto gen = lines(generated), orig = lines(scxSource);
        result.index->remapLines(
            [&](int l) {
                int o = remapLine(l);
                bool same = l >= 0 && l < (int)gen.size() && o < (int)orig.size() && gen[l] == orig[o];
                return same ? o : -1;
            },
            remapLine);
    }

    return result;
}

// ── symbol lookup ───────────────────────────────────────────────────────────
// The identifier under the cursor, its range, and the 'X' of an 'X::word'
// spelling ("File::drop", "Vec::new", "std::alloc").
struct WordAt {
    std::string word, qualifier;
    int line = 0, start = 0, end = 0;
};

static WordAt wordUnder(const std::string &source, int line, int col) {
    WordAt w;
    size_t pos = 0;
    for (int l = 0; l < line; ++l) {
        pos = source.find('\n', pos);
        if (pos == std::string::npos) return w;
        ++pos;
    }
    size_t eol = source.find('\n', pos);
    std::string text = source.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    auto isWord = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
    if (col < 0 || col > (int)text.size()) return w;
    int s = col, e = col;
    while (s > 0 && isWord(text[s - 1])) --s;
    while (e < (int)text.size() && isWord(text[e])) ++e;
    if (s == e) return w;
    w.word = text.substr(s, e - s);
    w.line = line; w.start = s; w.end = e;
    int q = s;
    while (q > 0 && text[q - 1] == ' ') --q;
    if (q >= 2 && text[q - 1] == ':' && text[q - 2] == ':') {
        int qe = q - 2;
        while (qe > 0 && text[qe - 1] == ' ') --qe;
        int qs = qe;
        while (qs > 0 && isWord(text[qs - 1])) --qs;
        w.qualifier = text.substr(qs, qe - qs);
    }
    return w;
}

// Every symbol 'w' may name, best first: one of the qualifier's struct
// ('File::drop' -> File's drop, not Vec's), then one in this document, then
// a definition over a declaration.
static std::vector<const SymbolInfo *> candidates(const AnalysisResult &result, const WordAt &w,
                                                  const std::string &uri) {
    std::vector<const SymbolInfo *> out;
    bool ownerMatch = false;
    for (auto &sym : result.symbols) {
        if (sym.name != w.word) continue;
        out.push_back(&sym);
        if (!w.qualifier.empty() && sym.owner == w.qualifier) ownerMatch = true;
    }
    if (ownerMatch)
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [&](const SymbolInfo *s) { return s->owner != w.qualifier; }),
                  out.end());
    auto score = [&](const SymbolInfo *s) {
        return (s->docUri == uri ? 4 : 0) + (s->hasBody ? 2 : 0) + (s->owner.empty() ? 1 : 0);
    };
    std::stable_sort(out.begin(), out.end(),
                     [&](const SymbolInfo *a, const SymbolInfo *b) { return score(a) > score(b); });
    return out;
}

// ── Unfinished code ───────────────────────────────────────────────────────────

static size_t offsetOf(const std::string &source, int line, int col) {
    size_t pos = 0;
    for (int l = 0; l < line; ++l) {
        pos = source.find('\n', pos);
        if (pos == std::string::npos) return source.size();
        ++pos;
    }
    return std::min(pos + std::max(0, col), std::min(source.find('\n', pos), source.size()));
}

// What the document would mean if the code ended at 'offset': the text up to
// there, 'insert', and whatever closes the brackets left open; the rest of
// that declaration is dropped, the ones after it stay (on their lines). For
// asking about a function the parser can't read as it is. Null if that
// can't be read either.
static std::shared_ptr<Index> probe(const AnalysisResult &result, const std::string &source,
                                    size_t offset, const std::string &insert) {
    if (result.transpiled) return nullptr;
    auto t = lexRaw(source);
    size_t n = 0;
    while (n < t.size() && t[n].offset < offset) ++n;

    struct Open { char c = 0; bool init = false, isDo = false, type = false, ns = false; int semis = 0; };
    std::vector<Open> open;
    size_t declStart = 0;
    for (size_t i = 0; i < n; ++i) {
        if (t[i].directive) continue;
        const std::string &x = t[i].text;
        const std::string prev = i ? t[i - 1].text : "";
        if (x == "(" || x == "[") {
            Open o;
            o.c     = x[0];
            o.semis = prev == "for" ? 0 : 2;
            open.push_back(o);
        } else if (x == "{") {
            Open o;
            o.c = '{';
            bool nested = !open.empty() && (open.back().c != '{' || open.back().init);
            o.init = nested || prev == "=" || prev == "return" || prev == ",";
            o.isDo = prev == "do";
            static const std::set<std::string> kTypes = {"struct", "union", "enum", "trait", "packed", "typedef"};
            if (!o.init && prev != ")")
                for (size_t k = declStart; k < i; ++k) {
                    if (kTypes.count(t[k].text)) o.type = true;
                    if (t[k].text == "namespace") o.ns = true;
                }
            open.push_back(o);
            declStart = i + 1;
        } else if (x == ")" || x == "]" || x == "}") {
            std::string cs;
            for (const auto &o : open) cs += o.c;
            closeBracket(cs, x[0]);
            open.resize(cs.size());
            declStart = i + 1;
        } else if (x == ";") {
            if (!open.empty()) ++open.back().semis;
            else declStart = i + 1;
            if (!open.empty() && open.back().c == '{') declStart = i + 1;
        }
    }
    auto chunks = topLevelChunks(t);
    size_t rest = source.size();
    for (const auto &c : chunks)
        if (t[c.first].offset >= offset) { rest = t[c.first].offset; break; }
    bool keepNs = rest < source.size();

    std::string text = source.substr(0, offset) + insert;
    bool ended = false;   // the current statement has its ';'
    for (size_t i = open.size(); i-- > 0;) {
        const Open &o = open[i];
        if (o.ns && keepNs) continue;
        if (o.c == '(') {
            for (int k = o.semis; k < 2; ++k) text += ';';
            text += ')';
        } else if (o.c == '[') {
            text += ']';
        } else if (o.init) {
            text += '}';
        } else {
            if (!ended) text += ';';
            text += o.isDo ? "}while(0);" : o.type ? "};" : "}";
            ended = true;
        }
    }
    if (!ended) text += ';';
    // The rest of the declaration, but for its directives, which can be the
    // other half of an #if.
    std::string gap = source.substr(offset, rest - offset);
    std::vector<char> keep(gap.size(), 0);
    for (size_t i = n; i < t.size() && t[i].offset < rest; ++i)
        if (t[i].directive)
            for (size_t k = t[i].offset - offset; k < gap.size() && gap[k] != '\n'; ++k) keep[k] = 1;
    for (size_t k = 0; k < gap.size(); ++k) if (gap[k] != '\n' && !keep[k]) gap[k] = ' ';
    text += gap;
    text += source.substr(rest);

    std::vector<Range> blanked;
    auto fe = parseRecovering(internFilename(result.uri), text, result.opts, 4, blanked);
    if (!fe) return nullptr;
    auto ix = checkAndIndex(*fe, result.uri, text, result.opts);
    ix->partial = true;
    ix->blanked = std::move(blanked);
    return ix;
}

// ── resolve ───────────────────────────────────────────────────────────────────
// The name at a position and what it means: from the document's index, or
// if it is in a declaration that didn't parse, from a probe.
struct Resolved {
    std::shared_ptr<Index> index;
    const NavOccurrence   *occ = nullptr;
    const NavSymbol &symbol() const { return index->symbols[occ->symbol]; }
};

static Resolved resolve(const AnalysisResult &result, const std::string &source, int line, int col) {
    Resolved r;
    WordAt w = wordUnder(source, line, col);
    if (w.word.empty()) return r;
    r.index = result.index;
    if (r.index) r.occ = r.index->at(line, col);
    if (r.occ || (r.index && !r.index->isBlanked(line, col))) return r;
    if (auto ix = probe(result, source, offsetOf(source, w.line, w.end), "")) {
        r.occ   = ix->at(w.line, w.start);
        r.index = std::move(ix);
    }
    return r;
}

// For a name the index has nothing on: whether looking it up by name alone
// is fair (it is code, not a comment or string), and if it is a member.
static bool isLooseName(const std::string &source, int line, int col, bool &member) {
    for (const auto &t : lexRaw(source))
        if (t.kind == RawToken::Word && t.line == line && t.col <= col && col <= t.col + (int)t.text.size()) {
            member = t.member;
            return true;
        }
    return false;
}

static std::vector<const SymbolInfo *> looseCandidates(const AnalysisResult &result, const std::string &source,
                                                       const WordAt &w, int line, int col) {
    bool member = false;
    if (!isLooseName(source, line, col, member)) return {};
    auto out = candidates(result, w, result.uri);
    if (member)
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [](const SymbolInfo *s) { return s->kind != SymKind::Method; }),
                  out.end());
    return out;
}

// ── hover ─────────────────────────────────────────────────────────────────────
std::optional<Hover> hover(const AnalysisResult &result,
                           const std::string &source,
                           int line, int col) {
    WordAt w = wordUnder(source, line, col);
    if (w.word.empty()) return std::nullopt;
    Hover h;
    h.range = {{w.line, w.start}, {w.line, w.end}};
    Resolved r = resolve(result, source, line, col);
    if (r.occ) {
        h.contents = "```safec\n" + r.symbol().detail + "\n```";
        return h;
    }
    auto cands = looseCandidates(result, source, w, line, col);
    if (cands.empty()) return std::nullopt;

    // One signature per distinct declaration (a method's declaration in its
    // struct and its definition print the same), at most a handful when an
    // unqualified method name could be several structs' (v.push(...)).
    std::vector<std::string> sigs;
    for (auto *c : cands) {
        if (std::find(sigs.begin(), sigs.end(), c->typeStr) == sigs.end()) sigs.push_back(c->typeStr);
        if (sigs.size() == 6) break;
    }
    h.contents = "```safec\n";
    for (size_t i = 0; i < sigs.size(); ++i) h.contents += (i ? "\n" : "") + sigs[i];
    h.contents += "\n```";
    return h;
}

// ── complete ──────────────────────────────────────────────────────────────────
// What the pseudo-members of a non-struct type are (Sema resolves these
// itself; there is no declaration for them).
static void builtinMembers(safec::TypePtr t, std::vector<CompletionItem> &items) {
    if (!t) return;
    auto method = [&](const char *name, const std::string &detail) {
        items.push_back({name, CompletionItemKind::Method, detail, ""});
    };
    auto field = [&](const char *name, const std::string &detail) {
        items.push_back({name, CompletionItemKind::Field, detail, ""});
    };
    bool optional = t->kind == safec::TypeKind::Optional;
    bool nullable = t->kind == safec::TypeKind::Pointer ||
                    (t->kind == safec::TypeKind::Reference && static_cast<safec::ReferenceType &>(*t).nullable);
    if (nullable) method("is_null", "bool is_null()");
    if (optional) method("is_none", "bool is_none()");
    if (nullable || optional) {
        std::string v = displayType(optional ? static_cast<safec::OptionalType &>(*t).inner : t);
        method("default", v + " default(" + v + " fallback)");
    }
    if (t->kind == safec::TypeKind::Slice) {
        field("len", "long len");
        field("ptr", displayType(static_cast<safec::SliceType &>(*t).element) + "* ptr");
    }
}

static std::vector<CompletionItem> completeMember(const AnalysisResult &result, const std::string &source,
                                                  const std::vector<RawToken> &before, size_t wordStart) {
    const RawToken &dot = before.back();   // '.', or the '>' of '->'
    int col = dot.text == ">" ? dot.col - 1 : dot.col;
    const std::string prev = before.size() > 1 ? before[before.size() - 2].text : "";
    std::shared_ptr<Index> ix = result.index;
    const Index::Access *found = nullptr;
    auto look = [&] {
        found = nullptr;
        if (!ix) return;
        for (const auto &a : ix->accesses)
            if (a.dot.line == dot.line && a.dot.character == col) found = &a;
    };
    look();
    if (!found) {
        bool designator = prev == "{" || prev == ",";
        if (auto p = probe(result, source, wordStart, designator ? "__lsp_probe__ = 0" : "__lsp_probe__")) {
            ix = p;
            look();
        }
    }
    std::vector<CompletionItem> items;
    if (!ix) return items;
    std::vector<int> members;
    if (found) {
        builtinMembers(found->base, items);
        members = ix->membersOf(found->base);
    } else if (ix->structs.count(prev)) {
        // 'Shape.radius(5.0)': building a tagged union.
        members = ix->membersOf(std::make_shared<safec::StructType>(prev, false));
    }
    for (int m : members) {
        const NavSymbol &s = ix->symbols[m];
        if (s.isStatic) continue;
        items.push_back({s.name, s.kind == NavKind::Method ? CompletionItemKind::Method : CompletionItemKind::Field,
                         s.detail, ""});
    }
    return items;
}

static void completeLocals(const AnalysisResult &result, const std::string &source, size_t wordStart,
                           int line, int col, std::vector<CompletionItem> &items) {
    std::shared_ptr<Index> ix = result.index;
    if (!ix || ix->isBlanked(line, col)) ix = probe(result, source, wordStart, "__lsp_probe__");
    if (!ix) return;
    auto before = [](const Position &a, const Position &b) {
        return a.line != b.line ? a.line < b.line : a.character < b.character;
    };
    std::map<std::string, const NavSymbol *> visible;   // the innermost of each name
    Position here{line, col};
    for (const auto &s : ix->symbols) {
        if ((s.kind != NavKind::Local && s.kind != NavKind::Param) || s.decls.empty()) continue;
        if (before(here, s.from) || before(s.to, here)) continue;
        auto &v = visible[s.name];
        if (!v || before(v->from, s.from)) v = &s;
    }
    for (auto &[name, s] : visible) items.push_back({name, CompletionItemKind::Variable, s->detail, ""});
}

std::vector<CompletionItem> complete(const AnalysisResult &result, const std::string &source, int line, int col) {
    std::vector<CompletionItem> items;
    std::set<std::pair<std::string, std::string>> seen;   // (label, detail)

    size_t offset = offsetOf(source, line, col);
    RawEnd end;
    auto before = lexRaw(source.substr(0, offset), &end);
    if (end != RawEnd::Code) return items;   // in a comment or string
    size_t wordStart = offset;
    if (!before.empty() && before.back().kind == RawToken::Word &&
        before.back().offset + before.back().text.size() == offset) {
        wordStart = before.back().offset;
        before.pop_back();
    }
    if (!before.empty() && !before.back().directive) {
        const RawToken &p = before.back();
        bool arrow = p.text == ">" && p.offset > 0 && source[p.offset - 1] == '-';
        if (p.text == "." || arrow) return completeMember(result, source, before, wordStart);
        if (p.text != ":" || source[p.offset - (p.offset > 0)] != ':')   // not 'X::'
            completeLocals(result, source, wordStart, line, col, items);
        for (auto &i : items) seen.insert({i.label, i.detail});
    }

    // All top-level symbols (a function declared in a header and defined
    // here, or a method declared in its struct and defined out of line, once)
    for (auto &sym : result.symbols) {
        if (!seen.insert({sym.name, sym.typeStr}).second) continue;
        CompletionItem item;
        item.label  = sym.name;
        item.detail = sym.typeStr;
        switch (sym.kind) {
        case SymKind::Function:  item.kind = CompletionItemKind::Function; break;
        case SymKind::Method:    item.kind = CompletionItemKind::Method;   break;
        case SymKind::Struct:    item.kind = CompletionItemKind::Struct;   break;
        case SymKind::Enum:      item.kind = CompletionItemKind::Enum;     break;
        case SymKind::GlobalVar: item.kind = CompletionItemKind::Variable; break;
        case SymKind::TypeAlias: item.kind = CompletionItemKind::Class;    break;
        case SymKind::Newtype:   item.kind = CompletionItemKind::Class;    break;
        case SymKind::Region:    item.kind = CompletionItemKind::Module;   break;
        }
        items.push_back(std::move(item));
    }

    if (result.index)
        for (auto &s : result.index->symbols)
            if (s.kind == NavKind::Enumerator && seen.insert({s.name, s.detail}).second)
                items.push_back({s.name, CompletionItemKind::EnumMember, s.detail, ""});

    // SafeC keywords
    for (const char **kw = kKeywords; *kw; ++kw) {
        if (!seen.insert({*kw, ""}).second) continue;
        CompletionItem item;
        item.label = *kw;
        item.kind  = CompletionItemKind::Keyword;
        items.push_back(std::move(item));
    }

    return items;
}

// ── definition ────────────────────────────────────────────────────────────────
std::optional<Location> definition(const AnalysisResult &result,
                                   const std::string &source,
                                   const std::string &uri,
                                   int line, int col) {
    WordAt w = wordUnder(source, line, col);
    if (w.word.empty()) return std::nullopt;
    Resolved r = resolve(result, source, line, col);
    if (r.occ) {
        // The definition if there is one, else the first declaration.
        const NavDecl *best = nullptr;
        for (const auto &d : r.symbol().decls)
            if (!d.uri.empty() && (!best || (d.isDef && !best->isDef))) best = &d;
        if (!best) return std::nullopt;
        return Location{best->uri, best->range};
    }
    auto cands = looseCandidates(result, source, w, line, col);
    if (cands.empty()) return std::nullopt;
    const SymbolInfo *best = cands.front();
    // A C header's imported declarations have no file to jump to
    // ("<stdio.h>" is the importer's name for them, not a path).
    if (best->docUri.rfind("file://<", 0) == 0) return std::nullopt;
    Location loc;
    loc.uri   = best->docUri.empty() ? uri : best->docUri;
    loc.range = best->nameRange;
    return loc;
}

// ── references ────────────────────────────────────────────────────────────────
// Whether two documents' symbols are one and the same: declared in the same
// file under the same name. Never for a local.
static bool sameSymbol(const NavSymbol &a, const NavSymbol &b) {
    if (a.isLocal() || a.kind == NavKind::TypeParam || a.kind != b.kind || a.name != b.name || a.owner != b.owner)
        return false;
    for (const auto &x : a.decls)
        for (const auto &y : b.decls)
            if (!x.uri.empty() && !y.uri.empty() && uriToPath(x.uri) == uriToPath(y.uri)) return true;
    return false;
}

std::vector<Location> references(const AnalysisResult &result, const std::string &source, int line, int col,
                                 bool includeDeclaration, const std::vector<const AnalysisResult *> &others) {
    std::vector<Location> out;
    Resolved r = resolve(result, source, line, col);
    if (!r.occ) return out;
    std::set<std::tuple<std::string, int, int>> seen;
    auto push = [&](const std::string &uri, const Range &range) {
        if (seen.insert({uriToPath(uri), range.start.line, range.start.character}).second) out.push_back({uri, range});
    };
    const NavSymbol &s = r.symbol();
    for (const auto &o : r.index->occurrences)
        if (o.symbol == r.occ->symbol && (includeDeclaration || !o.isDecl)) push(result.uri, o.range);
    for (const auto *other : others) {
        if (!other->index) continue;
        for (const auto &o : other->index->occurrences)
            if (sameSymbol(s, other->index->symbols[o.symbol]) && (includeDeclaration || !o.isDecl))
                push(other->uri, o.range);
    }
    if (includeDeclaration)
        for (const auto &d : s.decls) if (!d.uri.empty()) push(d.uri, d.range);
    return out;
}

// ── rename ────────────────────────────────────────────────────────────────────
RenameResult renameAt(const AnalysisResult &result, int line, int col, const std::string &newName,
                      const std::vector<const AnalysisResult *> &others) {
    RenameResult r;
    if (result.transpiled) {
        r.error = "rename is not available in .scx files";
        return r;
    }
    if (!result.index) {
        r.error = "cannot rename while the document does not parse";
        return r;
    }
    r = rename(*result.index, line, col, newName);
    if (!r.error.empty()) return r;
    const NavSymbol &s = result.index->symbols[r.symbol];
    for (const auto *other : others) {
        if (!other->index) continue;
        for (const auto &o : other->index->occurrences)
            if (sameSymbol(s, other->index->symbols[o.symbol])) {
                r.error = "cannot rename '" + s.name + "': it is also used in " + uriToPath(other->uri);
                r.edits.clear();
                return r;
            }
    }
    return r;
}

// ── signatureHelp ─────────────────────────────────────────────────────────────
// A value of function type is called by that type's signature.
static bool describeCallable(const NavSymbol &s, SignatureHelp &h, bool &variadic) {
    if (s.isCallable) {
        h.label    = s.detail;
        h.params   = s.params;
        variadic   = s.isVariadic;
        return true;
    }
    safec::TypePtr t = s.type;
    while (t && (t->kind == safec::TypeKind::Reference || t->kind == safec::TypeKind::Pointer))
        t = t->kind == safec::TypeKind::Reference ? static_cast<safec::ReferenceType &>(*t).base
                                                  : static_cast<safec::PointerType &>(*t).base;
    if (!t || t->kind != safec::TypeKind::Function) return false;
    auto &ft = static_cast<safec::FunctionType &>(*t);
    h.label = displayType(ft.returnType) + " " + s.name + "(";
    for (size_t i = 0; i < ft.paramTypes.size(); ++i) {
        if (i) h.label += ", ";
        int start = (int)h.label.size();
        h.label += displayType(ft.paramTypes[i]);
        h.params.push_back({start, (int)h.label.size()});
    }
    variadic = ft.variadic;
    h.label += variadic ? (ft.paramTypes.empty() ? "...)" : ", ...)") : ")";
    return true;
}

std::optional<SignatureHelp> signatureHelp(const AnalysisResult &result, const std::string &source,
                                           int line, int col) {
    size_t offset = offsetOf(source, line, col);
    RawEnd end;
    auto t = lexRaw(source.substr(0, offset), &end);
    if (end == RawEnd::LineComment || end == RawEnd::BlockComment) return std::nullopt;

    // Back to the '(' the cursor is in, past the brackets closed since.
    int depth = 0, commas = 0;
    size_t i = t.size();
    bool found = false;
    while (i-- > 0) {
        if (t[i].directive) return std::nullopt;
        const std::string &x = t[i].text;
        if (x == ")" || x == "]" || x == "}") ++depth;
        else if (depth > 0) depth -= x == "(" || x == "[" || x == "{";
        else if (x == "(") { found = true; break; }
        else if (x == "[" || x == "{") commas = 0;
        else if (x == ",") ++commas;
        else if (x == ";") return std::nullopt;
    }
    if (!found || i == 0) return std::nullopt;
    size_t open = i, name = i - 1;
    if (t[name].text == ">") {   // f<int>(
        int angle = 0;
        do {
            angle += t[name].text == ">" ? 1 : t[name].text == "<" ? -1 : 0;
        } while (angle > 0 && name-- > 0);
        if (name == 0 || name >= t.size()) return std::nullopt;
        --name;
    }
    if (t[name].kind != RawToken::Word) return std::nullopt;

    std::shared_ptr<Index> ix = result.index;
    const NavOccurrence *occ = ix ? ix->at(t[name].line, t[name].col) : nullptr;
    if (!occ && (!ix || ix->isBlanked(t[name].line, t[name].col))) {
        ix = probe(result, source, t[open].offset + 1, "");
        occ = ix ? ix->at(t[name].line, t[name].col) : nullptr;
    }
    if (!occ || occ->isDecl) return std::nullopt;
    SignatureHelp h;
    bool variadic = false;
    if (!describeCallable(ix->symbols[occ->symbol], h, variadic)) return std::nullopt;
    h.activeParameter = commas;
    if (variadic && !h.params.empty()) h.activeParameter = std::min(commas, (int)h.params.size() - 1);
    return h;
}

// ── documentSymbols ──────────────────────────────────────────────────────────
std::vector<DocumentSymbol> documentSymbols(const AnalysisResult &result) {
    auto mine = [&](const SymbolInfo &s) { return s.docUri.empty() || s.docUri == result.uri; };
    // Methods defined in this document: their in-struct declarations
    // (which Sema adds to the TU too) aren't listed again.
    std::set<std::string> defined;
    for (auto &s : result.symbols)
        if (mine(s) && s.kind == SymKind::Method && s.hasBody) defined.insert(s.owner + "::" + s.name);

    std::vector<DocumentSymbol> syms;
    std::set<std::string> listed;
    for (auto &s : result.symbols) {
        if (!mine(s)) continue;   // from a header
        std::string name = s.owner.empty() ? s.name : s.owner + "::" + s.name;
        if (s.kind == SymKind::Method && !s.hasBody && defined.count(name)) continue;
        if (s.kind == SymKind::Method && !listed.insert(name).second) continue;
        DocumentSymbol ds;
        ds.name  = name;
        ds.detail = s.typeStr;
        ds.range = s.range;
        ds.selectionRange = s.nameRange;
        switch (s.kind) {
        case SymKind::Function:  ds.kind = SymbolKind::Function;  break;
        case SymKind::Method:    ds.kind = SymbolKind::Method;    break;
        case SymKind::Struct:    ds.kind = SymbolKind::Struct;     break;
        case SymKind::Enum:      ds.kind = SymbolKind::Enum;       break;
        case SymKind::GlobalVar: ds.kind = SymbolKind::Variable;   break;
        case SymKind::TypeAlias: ds.kind = SymbolKind::Class;      break;
        case SymKind::Newtype:   ds.kind = SymbolKind::Class;      break;
        case SymKind::Region:    ds.kind = SymbolKind::Namespace;  break;
        }
        syms.push_back(std::move(ds));
    }
    return syms;
}

} // namespace lsp
