#pragma once
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>
#include "Protocol.h"
#include "safec/AST.h"
#include "safec/Token.h"

namespace lsp {

// ── Raw source tokens ────────────────────────────────────────────────────────
// The document as typed, before preprocessing: what an edit has to be
// expressed in, and what is left to look at when the compiler's own parser
// gives up on unfinished code.
struct RawToken {
    enum Kind { Word, Number, String, Punct };
    Kind        kind = Punct;
    std::string text;                 // "" for a string/char literal
    size_t      offset = 0;           // of its first byte in the source
    int         line = 0, col = 0;    // 0-based, in bytes
    bool        directive = false;    // on a preprocessor directive line
    bool        member    = false;    // follows '.' or '->'
};

// How the source ends: in code, or inside an unterminated literal/comment.
enum class RawEnd { Code, String, Char, LineComment, BlockComment };

std::vector<RawToken> lexRaw(const std::string &source, RawEnd *end = nullptr);

// ── NavSymbol ────────────────────────────────────────────────────────────────

enum class NavKind {
    Function, Method, Struct, Enum, Enumerator, Global, Alias, Newtype, Region, Trait,
    Field, Param, Local, TypeParam, Label
};

struct NavDecl {
    std::string uri;      // "" when it has no place to jump to (a C header import)
    Range       range;    // the name
    bool        isDef = false;
};

struct NavSymbol {
    NavKind              kind = NavKind::Local;
    std::string          name;
    std::string          owner;      // a field's/method's struct
    std::string          detail;     // the declaration, as hover shows it
    safec::TypePtr       type;       // a variable's or field's type
    std::vector<NavDecl> decls;
    bool                 isStatic  = false;   // a static method
    bool                 isCallable = false;  // 'detail' is a call signature
    std::vector<std::pair<int, int>> params;  // each parameter's [start, end) in 'detail'
    bool                 isVariadic = false;
    // A local, parameter or label: where it is visible, and the function
    // (or declaration) outside which it can't be mentioned.
    Position from, to;
    Range    function;

    bool isLocal() const {
        return kind == NavKind::Param || kind == NavKind::Local || kind == NavKind::Label;
    }
};

struct NavOccurrence {
    Range range;
    int   symbol = -1;
    bool  isDecl = false;
};

// ── Index ────────────────────────────────────────────────────────────────────
// Every name in one document that the compiler's AST resolves, and what it
// resolves to. Built once per analysis (buildIndex); positions are 0-based
// byte columns in the document as typed, macro expansion undone.
struct Index {
    bool valid = false;
    // Built with some declarations blanked out because they don't parse
    // (see Analysis.cpp's recovery): enough to navigate the rest, not to
    // rename.
    bool partial = false;
    std::vector<Range> blanked;

    std::string                uri;
    std::vector<NavSymbol>     symbols;
    std::vector<NavOccurrence> occurrences;   // in source order

    // A struct's members, by struct name (instances of a generic struct
    // under their mangled name too).
    struct Struct {
        std::vector<int>         members;     // fields, then methods
        std::vector<std::string> anonymous;   // anonymous struct/union members' types
    };
    std::unordered_map<std::string, Struct> structs;
    // Typedef name -> what it names (types a generic template mentions
    // aren't resolved by Sema).
    std::unordered_map<std::string, safec::TypePtr> aliases;

    // Every '.'/'->' in the document and the type to its left.
    struct Access { Position dot; safec::TypePtr base; };
    std::vector<Access> accesses;

    // For rename: every identifier as typed, with the occurrence it is (-1:
    // unresolved), the macros in effect, and the global names in scope.
    struct Word { RawToken token; int symbol = -1; };
    std::vector<Word> words;
    struct Macro { std::vector<std::string> params; std::string body; };
    std::unordered_map<std::string, Macro> macros;
    std::unordered_map<std::string, int> globals;   // mangled name -> symbol
    std::vector<std::string> traitMethods;
    // Symbols with a use the edit can't be made for: one written by a macro
    // body, or a name that means different symbols in different instances
    // of a generic.
    std::map<int, std::string> pinned;

    // Where each top-level declaration's name is (outline, definition).
    struct DeclPlace { std::string uri; Range name, full; };
    std::unordered_map<const safec::Decl *, DeclPlace> places;

    const NavOccurrence *at(int line, int col) const;
    // The members visible after '.' on a value of type 't'.
    std::vector<int> membersOf(const safec::TypePtr &t) const;
    bool isBlanked(int line, int col) const;
    // Moves every position to line map(line); a name on a line map() maps to
    // -1 is dropped (generated text the user never typed).
    void remapLines(const std::function<int(int)> &exact, const std::function<int(int)> &nearest);
};

struct IndexInput {
    std::string                        uri;
    const std::string                 *source = nullptr;     // as typed
    std::vector<std::string>           fileNames;            // the names 'source' is known by in locations
    const std::vector<safec::Token>   *tokens = nullptr;     // what the parser saw
    const safec::TranslationUnit      *tu     = nullptr;     // after Sema
    std::unordered_map<std::string, Index::Macro> macros;
    // A type as written in source ('Vec<int>', not 'Vec_int').
    std::function<std::string(const safec::TypePtr &)> displayInstance;
};

Index buildIndex(const IndexInput &in);

// ── Rename ───────────────────────────────────────────────────────────────────
// The edits that rename the symbol at (line, col), or why it can't be done
// ('error' non-empty). 'newName' empty: only check that it could be.
struct RenameResult {
    std::string        error;
    int                symbol = -1;
    Range              range;       // the name under the cursor
    std::vector<Range> edits;
};
RenameResult rename(const Index &index, int line, int col, const std::string &newName);

// ── Display (Analysis.cpp) ───────────────────────────────────────────────────
std::string displayType(const safec::TypePtr &t);
std::string genericPrefix(const std::vector<safec::GenericParam> &gp);
std::string sourceName(const safec::FunctionDecl &fn);
std::string signature(const safec::FunctionDecl &fn, std::vector<std::pair<int, int>> *params = nullptr);
std::string structSignature(const safec::StructDecl &sd);
std::string fileUri(const std::string &path);

} // namespace lsp
