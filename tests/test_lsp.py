#!/usr/bin/env python3
"""Drives sc-lsp over stdio and checks what it answers.

    python3 tests/test_lsp.py <path to sc-lsp> [test name...]

Sources mark positions with <name> (removed before the server sees them), so
a test reads as the code it is about.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import threading

TIMEOUT = 60


class Server:
    def __init__(self, exe, options=None):
        self.proc = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.next_id = 0
        self.diagnostics = {}
        self.init = self.request("initialize", {
            "capabilities": {}, "initializationOptions": options or {}})["result"]
        self.notify("initialized", {})

    def send(self, *messages):
        data = b""
        for m in messages:
            body = json.dumps(dict(m, jsonrpc="2.0")).encode()
            data += b"Content-Length: %d\r\n\r\n%s" % (len(body), body)
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def read(self):
        watchdog = threading.Timer(TIMEOUT, self.proc.kill)
        watchdog.start()
        try:
            length = None
            while True:
                line = self.proc.stdout.readline()
                if not line:
                    raise AssertionError("server died (exit status %s)" % self.proc.wait())
                if line == b"\r\n":
                    break
                if line.lower().startswith(b"content-length:"):
                    length = int(line.split(b":")[1])
            return json.loads(self.proc.stdout.read(length))
        finally:
            watchdog.cancel()

    def answer(self, id):
        while True:
            m = self.read()
            if m.get("id") == id:
                return m
            if m.get("method") == "textDocument/publishDiagnostics":
                self.diagnostics[m["params"]["uri"]] = m["params"]["diagnostics"]

    def request(self, method, params):
        self.next_id += 1
        self.send({"id": self.next_id, "method": method, "params": params})
        return self.answer(self.next_id)

    def notify(self, method, params):
        self.send({"method": method, "params": params})

    def close(self):
        self.request("shutdown", {})
        self.notify("exit", {})
        return self.proc.wait(TIMEOUT)


def utf16(s):
    return len(s.encode("utf-16-le")) // 2


class Doc:
    """An open document; 'marked' has <name> where doc.at['name'] points."""

    def __init__(self, server, uri, marked):
        self.server, self.uri, self.at = server, uri, {}
        self.text = self._strip(marked)
        server.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "safec", "version": 1, "text": self.text}})

    def _strip(self, marked):
        out = ""
        for part in re.split(r"(<[a-z]+\d*>)", marked):
            name = part[1:-1]
            if part.startswith("<") and name not in MARK_EXEMPT and part.endswith(">"):
                line = out.count("\n")
                self.at[name] = {"line": line, "character": utf16(out[out.rfind("\n") + 1:])}
            else:
                out += part
        return out

    def ask(self, method, mark, **extra):
        return self.server.request("textDocument/" + method, dict(
            {"textDocument": {"uri": self.uri}, "position": self.at[mark]}, **extra))

    def result(self, method, mark, **extra):
        r = self.ask(method, mark, **extra)
        assert "result" in r, r
        return r["result"]

    def diagnostics(self):
        self.server.request("textDocument/documentSymbol", {"textDocument": {"uri": self.uri}})
        return self.server.diagnostics[self.uri]

    def text_at(self, r):
        assert r["start"]["line"] == r["end"]["line"], r
        line = self.text.split("\n")[r["start"]["line"]].encode("utf-16-le")
        return line[2 * r["start"]["character"]:2 * r["end"]["character"]].decode("utf-16-le")

    # What a feature says at a mark, in terms of marks and text.
    def hover(self, mark):
        h = self.result("hover", mark)
        return h and h["contents"]["value"].replace("```safec\n", "").replace("\n```", "")

    def definition(self, mark):
        """The mark the definition's name starts at."""
        d = self.result("definition", mark)
        if d is None:
            return None
        assert d["uri"] == self.uri, d
        assert d["range"]["end"]["character"] > d["range"]["start"]["character"], "empty range: %s" % d
        return self.mark_of(d["range"]["start"])

    def mark_of(self, pos):
        names = [n for n, p in self.at.items() if p == pos]
        return names[0] if names else pos

    def references(self, mark, decl=True):
        refs = self.result("references", mark, context={"includeDeclaration": decl})
        return sorted(str(self.mark_of(r["range"]["start"])) for r in refs if r["uri"] == self.uri)

    def rename(self, mark, new):
        """The document after the rename."""
        r = self.ask("rename", mark, newName=new)
        assert "result" in r, "refused: %s" % r
        assert list(r["result"]["changes"]) == [self.uri], r
        lines = self.text.split("\n")
        edits = r["result"]["changes"][self.uri]
        for e in sorted(edits, key=lambda e: (e["range"]["start"]["line"], -e["range"]["start"]["character"])):
            a, b = e["range"]["start"], e["range"]["end"]
            assert a["line"] == b["line"]
            raw = lines[a["line"]].encode("utf-16-le")
            lines[a["line"]] = (raw[:2 * a["character"]] + e["newText"].encode("utf-16-le") +
                                raw[2 * b["character"]:]).decode("utf-16-le")
        return "\n".join(lines)

    def refuses(self, mark, new="fresh_name", because=""):
        r = self.ask("rename", mark, newName=new)
        assert "error" in r, "not refused: %s" % r
        assert because in r["error"]["message"], r["error"]

    def complete(self, mark):
        items = self.result("completion", mark)
        out = {}
        for i in items:
            out.setdefault(i["label"], i)
        return out

    def signature(self, mark):
        """(label, the active parameter's text)"""
        h = self.result("signatureHelp", mark)
        if h is None:
            return None
        s = h["signatures"][h["activeSignature"]]
        i = h["activeParameter"]
        active = None
        if i < len(s["parameters"]):
            a, b = s["parameters"][i]["label"]
            active = s["label"][a:b]
        return s["label"], active


MARK_EXEMPT = {"int", "std"}   # '<int>' in a test's source is SafeC


def eq(got, want):
    assert got == want, "\n    got  %r\n    want %r" % (got, want)


TESTS = []


def test(f=None, **options):
    """Registers a test; 'options' are the server's initializationOptions."""
    if f is None:
        return lambda g: test(g, **options)
    TESTS.append((f, options))
    return f


class Env:
    def __init__(self, server, dir):
        self.server, self.dir, self.n = server, dir, 0

    def open(self, marked, name=None):
        self.n += 1
        return Doc(self.server, "file://%s/%s" % (self.dir, name or "doc%d.sc" % self.n), marked)

    def write(self, name, text):
        with open(os.path.join(self.dir, name), "w", encoding="utf-8") as f:
            f.write(text)


SHADOW = """\
int <gx>x = 1;
int f(int <px>x) {
    int r = <pu>x;
    {
        int <lx>x = <ou>x + 1;
        r = r + <lu>x;
    }
    for (int <fx>x = 0; <fu>x < 3; <fi>x++) { r = r + <fb>x; }
    return r + <pe>x;
}
int g() { return <gu>x; }
"""

STRUCTS = """\
struct Point {
    int <fx>x;
    int <fy>y;
    int <md>sum(int <mp>extra) const;
};
struct Other { int <ox>x; };
int <mdef>Point::<mname>sum(int extra) const { return self.<sx>x + self.y + extra; }
int main() {
    struct Point <p>p;
    struct Other o;
    int <lx>x = 5;
    <pu>p.<ux>x = <ul>x;
    o.<uo>x = 2;
    struct Point q = { .<dx>x = 1, .y = 2 };
    return p.<call>sum(<arg>x) + q.<qx>x;
}
"""


# ── Hover, definition ────────────────────────────────────────────────────────

@test
def capabilities(env):
    caps = env.server.init["capabilities"]
    for c in ("hoverProvider", "definitionProvider", "documentSymbolProvider", "referencesProvider",
              "documentFormattingProvider"):
        eq(caps.get(c), True)
    eq(caps["renameProvider"], {"prepareProvider": True})
    assert "(" in caps["signatureHelpProvider"]["triggerCharacters"]
    assert "." in caps["completionProvider"]["triggerCharacters"]


@test
def locals_and_params(env):
    d = env.open(SHADOW)
    eq(d.diagnostics(), [])
    eq(d.hover("pu"), "int x")
    eq(d.definition("pu"), "px")
    eq(d.definition("ou"), "px")     # an initializer doesn't see its own variable
    eq(d.definition("lu"), "lx")
    eq(d.definition("fu"), "fx")
    eq(d.definition("fb"), "fx")
    eq(d.definition("pe"), "px")
    eq(d.definition("gu"), "gx")
    eq(d.definition("lx"), "lx")     # on the declaration itself


@test
def fields_and_methods(env):
    d = env.open(STRUCTS)
    eq(d.diagnostics(), [])
    eq(d.hover("ux"), "int Point::x")
    eq(d.hover("uo"), "int Other::x")
    eq(d.hover("ul"), "int x")
    eq(d.hover("p"), "Point p")
    assert "Point::sum(int extra) const" in d.hover("call"), d.hover("call")
    eq(d.definition("ux"), "fx")
    eq(d.definition("sx"), "fx")
    eq(d.definition("dx"), "fx")
    eq(d.definition("uo"), "ox")
    eq(d.definition("ul"), "lx")
    eq(d.definition("call"), "mname")   # the definition, not the declaration
    eq(d.definition("md"), "mname")


@test
def other_names(env):
    d = env.open("""\
enum Color { <r>RED, GREEN };
typedef int <al>Number;
generic<<tp>T> T <gf>pick(T a, T b) { return b; }
void <vf>run(int n, ...);
union Shape { double <rad>radius; int side; };
int main() {
    <alu>Number n = <ru>RED;
    int k = <gu>pick(n, 2);
    <lab>outer: for (int i = 0; i < 3; i++) { break <labu>outer; }
    union Shape s;
    unsafe { s.<radu>radius = 1.0; }
    return k;
}
""")
    eq(d.definition("ru"), "r")
    eq(d.hover("ru"), "enum Color { RED = 0 }")
    eq(d.definition("alu"), "al")
    eq(d.definition("gu"), "gf")
    eq(d.definition("labu"), "lab")
    eq(d.definition("radu"), "rad")


@test
def not_a_name(env):
    d = env.open("""\
int helper() { return 1; }
// call <c>helper here
int main() { char* s = "<s>helper"; return <n>42; }
""")
    for m in ("c", "s", "n"):
        eq(d.hover(m), None)
        eq(d.definition(m), None)


@test
def across_files(env):
    env.write("lib.h", "// é\nstruct Lib { int count; };\nint lib_add(int a, int b);\n")
    d = env.open("""\
#include "lib.h"
int main() { struct Lib l; l.<f>count = 1; return <c>lib_add(l.count, 2); }
""")
    eq(d.diagnostics(), [])
    r = d.result("definition", "c")
    assert r["uri"].endswith("/lib.h"), r
    eq(r["range"], {"start": {"line": 2, "character": 4}, "end": {"line": 2, "character": 11}})
    r = d.result("definition", "f")
    eq(r["range"], {"start": {"line": 1, "character": 17}, "end": {"line": 1, "character": 22}})
    d.refuses("c", because="outside this document")
    d.refuses("f", because="outside this document")
    eq("error" in d.ask("prepareRename", "c"), True)


@test(compatPreprocessor=True)
def macros(env):
    d = env.open("""\
#define TWICE(a) ((a) + (a))
#define GET_HIDDEN hidden
#define GET_COUNT count
int count = 0;
int main() {
    int <v>value = 1;
    int hidden = 2;
    int r = TWICE(<vu>value) + <va>value;
    return r + GET_HIDDEN + <hu>hidden + GET_COUNT;
}
""")
    eq(d.definition("vu"), "v")
    eq(d.definition("va"), "v")
    eq(d.references("v"), ["v", "va", "vu"])
    assert "TWICE(total) + total" in d.rename("vu", "total")
    d.refuses("hu", because="macro")
    d.refuses("vu", "count", "macro")   # would capture GET_COUNT's


@test
def outline(env):
    d = env.open(STRUCTS)
    syms = env.server.request("textDocument/documentSymbol", {"textDocument": {"uri": d.uri}})["result"]
    by = {s["name"]: s for s in syms}
    eq(d.text_at(by["Point"]["selectionRange"]), "Point")
    eq(d.text_at(by["main"]["selectionRange"]), "main")
    eq(d.text_at(by["Point::sum"]["selectionRange"]), "sum")
    eq(by["main"]["range"]["end"], {"line": d.text.count("\n") - 1, "character": 1})


# ── References, rename ───────────────────────────────────────────────────────

@test
def references(env):
    d = env.open(SHADOW)
    eq(d.references("pu"), ["ou", "pe", "pu", "px"])
    eq(d.references("lx"), ["lu", "lx"])
    eq(d.references("fi"), ["fb", "fi", "fu", "fx"])
    eq(d.references("gu"), ["gu", "gx"])
    eq(d.references("gu", decl=False), ["gu"])
    d = env.open(STRUCTS)
    eq(d.references("ux"), ["dx", "fx", "qx", "sx", "ux"])
    eq(d.references("uo"), ["ox", "uo"])
    eq(d.references("ul"), ["arg", "lx", "ul"])
    eq(d.references("call"), ["call", "md", "mname"])


@test
def references_in_open_documents(env):
    env.write("shared.h", "int shared_fn(int a);\n")
    a = env.open('#include "shared.h"\nint a() { return <c>shared_fn(1); }\n')
    b = env.open('#include "shared.h"\nint b() { return shared_fn(2); }\n')
    refs = a.result("references", "c", context={"includeDeclaration": False})
    eq(sorted(r["uri"] for r in refs), sorted([a.uri, b.uri]))


@test
def rename_shadowed(env):
    d = env.open(SHADOW)
    new = d.rename("lu", "inner")
    assert "int inner = x + 1;\n        r = r + inner;" in new, new
    eq(new.count("inner"), 2)
    new = d.rename("gx", "glob")
    eq(new.count("glob"), 2)
    assert "int glob = 1;" in new and "return glob; }" in new, new
    new = d.rename("pu", "arg")
    assert "int f(int arg)" in new and "int x = arg + 1;" in new and "return r + arg;" in new, new
    assert "for (int x = 0; x < 3; x++) { r = r + x; }" in new, new


@test
def rename_field_or_variable(env):
    d = env.open(STRUCTS)
    new = d.rename("ux", "left")
    eq(len(re.findall(r"\bleft\b", new)), 5)
    assert "p.left = x;" in new and "o.x = 2;" in new and "{ .left = 1" in new and "int x = 5;" in new, new
    new = d.rename("ul", "left")
    eq(len(re.findall(r"\bleft\b", new)), 3)
    assert "p.x = left;" in new and "p.sum(left)" in new, new
    new = d.rename("call", "total")
    eq(len(re.findall(r"\btotal\b", new)), 3)


@test
def prepare_rename(env):
    d = env.open(STRUCTS)
    r = d.result("prepareRename", "ux")
    eq((d.text_at(r["range"]), r["placeholder"]), ("x", "x"))
    eq(r["range"]["start"], d.at["ux"])


@test
def rename_refusals(env):
    d = env.open(SHADOW)
    d.refuses("pu", "r", "already used")         # would collide
    d.refuses("lu", "while", "keyword")
    d.refuses("lu", "1x", "not an identifier")
    d.refuses("lu", "", "empty")
    d.refuses("gu", "f", "already")
    d = env.open(STRUCTS)
    d.refuses("ux", "y", "already has a member")
    d = env.open("""\
int <f>helper() { return 1; }
#ifdef NOT_DEFINED
int other() { return helper(); }
#endif
int <m>main() { return helper(); }
""")
    d.refuses("f", because="line 3")             # not compiled: can't be told
    d.refuses("m")
    d = env.open("int f() { int <a>a = 1; return a; }\nint g( { return 0; }\n")
    d.refuses("a", because="does not parse")


@test
def rename_used_elsewhere(env):
    env.write("api.h", "int api_fn(int a);\n")
    h = env.open("struct Api { int <f>field; };\n", "api2.h")
    env.write("api2.h", h.text)
    eq(h.rename("f", "other"), "struct Api { int other; };\n")
    env.open('#include "api2.h"\nint use(struct Api a) { return a.field; }\n', "user.sc")
    h.refuses("f", because="user.sc")


# ── Signature help ───────────────────────────────────────────────────────────

@test
def signature_help(env):
    d = env.open("""\
struct P { int v; void set(int a, double b); };
void P::set(int a, double b) { self.v = a; }
int add(int left, int right) { return left + right; }
int main() {
    struct P p;
    p.set(<s0>1, <s1>2.0);
    fn int(int, int) f = add;
    int k = f(1, <fp>2);
    return add(<a0>add(1, <in1>2), <a1>3)<after>;
}
""")
    eq(d.diagnostics(), [])
    label, active = d.signature("s1")
    assert "P::set(int a, double b)" in label, label
    eq(active, "double b")
    eq(d.signature("s0")[1], "int a")
    eq(d.signature("a0"), ("int add(int left, int right)", "int left"))
    eq(d.signature("in1")[1], "int right")
    eq(d.signature("a1")[1], "int right")
    eq(d.signature("fp"), ("int f(int, int)", "int"))
    eq(d.signature("after"), None)


@test
def signature_help_unfinished(env):
    d = env.open("""\
int before(int b) { return b; }
int add(int left, int right) { return left + right; }
int main() {
    int n = 1;
    n = add(n, <c>
}
int later() { return 2; }
""")
    eq(d.signature("c"), ("int add(int left, int right)", "int right"))


# ── Completion ───────────────────────────────────────────────────────────────

@test
def completion_locals(env):
    d = env.open("""\
int f(int param) {
    int outer = 1;
    { int gone = 2; }
    double shadowed = 1.0;
    {
        int shadowed = param;
        int inner = 3;
        outer = <c>inner;
    }
    int later = 4;
    return later; // <cm>
}
int g() { int elsewhere = 1; return elsewhere; }
""")
    c = d.complete("c")
    for n in ("param", "outer", "inner", "f", "g", "return"):
        assert n in c, "%s not offered" % n
    for n in ("gone", "later", "elsewhere"):
        assert n not in c, "%s offered out of scope" % n
    eq(c["shadowed"]["detail"], "int shadowed")
    eq(d.complete("cm"), {})


@test
def completion_members(env):
    d = env.open(STRUCTS.replace("return p.<call>sum(<arg>x)", "return p.<c>sum(1)"))
    c = d.complete("c")
    eq(sorted(c), ["sum", "x", "y"])
    eq(c["x"]["detail"], "int Point::x")


UNFINISHED = """\
struct Point { int x; int y; int sum() const; };
int Point::sum() const { return self.x + self.y; }
struct Line { struct Point a; struct Point b; };
int before(int q) { return q; }
int main() {
    struct Line line;
    int total = 0;
    for (int i = 0; i < 3; i++) {
        if (total < 5) {
            %s
        }
    }
    return total;
}
int after() { int z = 1; return <z>z; }
"""


@test
def completion_unfinished(env):
    for code in ("line.a.<c>", "total = before(line.a.<c>", "total = line.b.s<c>"):
        c = env.open(UNFINISHED % code).complete("c")
        eq((code, sorted(c)), (code, ["sum", "x", "y"]))
    for code in ("total = <c>", "total = before(<c>", "to<c>", "if (<c>", "before(i, <c>"):
        c = env.open(UNFINISHED % code).complete("c")
        for n in ("total", "line", "i", "before", "after"):
            assert n in c, "%s not offered in %r" % (n, code)
        assert "z" not in c and "q" not in c, code


@test
def unfinished_leaves_the_rest(env):
    d = env.open(UNFINISHED.replace("struct Line line;", "struct Line <d>line;") % "<u>line.a.")
    assert d.diagnostics(), "no diagnostic for a syntax error"
    eq(d.hover("z"), "int z")
    eq(d.definition("u"), "d")
    names = [s["name"] for s in env.server.request(
        "textDocument/documentSymbol", {"textDocument": {"uri": d.uri}})["result"]]
    eq(names, ["Point", "Point::sum", "Line", "before", "main", "after"])


@test
def unbalanced_brackets(env):
    # An error stays in the function it is in, even when a namespace's '}'
    # makes up for the missing one.
    for code in ("if (true) {", "int n = (1;", "f(1, [", "g();)"):
        d = env.open("""\
namespace ns {
int first() { return 1; }
int broken() {
    %s
    return 2;
}
int last(int <p>arg) { return <u>arg + <f>first(); }
}
""" % code)
        assert d.diagnostics(), code
        eq((code, d.definition("u")), (code, "p"))
        assert "ns::first" in (d.hover("f") or ""), code
        d = env.open("namespace ns {\nint ok(int <p>arg) { return <u>arg; }\nint broken() {\n    %s\n}\n}\n" % code)
        eq((code, d.definition("u")), (code, "p"))


@test
def malformed(env):
    # Nothing typed may take the server down: every prefix of a document...
    text = (UNFINISHED % "line.a.x = before(line.b.y);").replace("<z>", "")
    uri = "file://%s/prefix.sc" % env.dir
    for n in range(0, len(text), 7):
        part = text[:n]
        env.server.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "safec", "version": 1, "text": part}})
        pos = {"line": part.count("\n"), "character": len(part) - part.rfind("\n") - 1}
        for m in ("hover", "definition", "completion", "signatureHelp", "references", "formatting",
                  "documentSymbol", "prepareRename"):
            env.server.request("textDocument/" + m, {"textDocument": {"uri": uri}, "position": pos})
    # ... and junk.
    for junk in ("", "}", "{{{{", "((((", "#", "#if\n", "\"", "/*", "a.", ".", "->", "f(", "int f() { \"",
                 "struct", "generic<", "match (", "\\", "é", "\x00", "#define X X\nX(", "}}}} int x; {{{{"):
        env.server.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "safec", "version": 1, "text": junk}})
        for line, ch in ((0, 0), (0, 1), (0, 99), (99, 0), (1, 1)):
            for m in ("hover", "completion", "signatureHelp", "references", "formatting", "rename"):
                env.server.request("textDocument/" + m, {
                    "textDocument": {"uri": uri}, "position": {"line": line, "character": ch}, "newName": "n"})
    r = env.server.request("textDocument/rename", {"textDocument": {"uri": uri}})
    eq(r["error"]["code"], -32602)


# ── Columns ──────────────────────────────────────────────────────────────────

@test
def utf16_columns(env):
    # 'é' is 2 bytes and 1 unit, '日' 3 and 1, '😀' 4 and 2.
    d = env.open("""\
int add(int a, int b) { return a + b; }
int main() {
    int n = 1; /* é日😀 */ int <v>val = <n>n;
    /* 😀😀 */ return add(<u>val, /* é */ <w>val) + <bad>nope;
}
""")
    eq(d.definition("u"), "v")
    eq(d.hover("w"), "int val")
    eq(d.references("v"), ["u", "v", "w"])
    r = d.result("hover", "u")["range"]
    eq(d.text_at(r), "val")
    assert "/* é日😀 */ int sum = n;\n    /* 😀😀 */ return add(sum, /* é */ sum)" in d.rename("w", "sum")
    eq(d.signature("w")[1], "int b")
    assert "val" in d.complete("w")
    eq([d.text_at(x["range"]) for x in d.diagnostics()], ["nope"])


# ── Formatting ───────────────────────────────────────────────────────────────

@test
def formatting(env):
    def edits(d):
        return env.server.request("textDocument/formatting", {
            "textDocument": {"uri": d.uri}, "options": {"tabSize": 2, "insertSpaces": True}})["result"]

    d = env.open("int main() {   \n  if (true) {\n return 1;\n}\n      return 0;  // é\n}")
    e = edits(d)
    eq(len(e), 1)
    eq(e[0]["range"], {"start": {"line": 0, "character": 0}, "end": {"line": 5, "character": 1}})
    want = "int main() {\n    if (true) {\n        return 1;\n    }\n    return 0;  // é\n}"
    eq(e[0]["newText"], want)
    eq(edits(env.open(want)), [])


# ── Positions through includes, transpiled files, queued edits ───────────────

@test
def short_path_after_include(env):
    # A short document path is padded for the preprocessor (Analysis.cpp).
    d = Doc(env.server, "file:///tmp/a.sc",
            "#include <std/mem.h>\nint <f>one() { return 1; }\nint two() { return <u>one() + <bad>nope; }\n")
    eq(d.definition("u"), "f")
    eq([(x["range"]["start"], x["message"].startswith("in ")) for x in d.diagnostics()], [(d.at["bad"], False)])


@test
def scx_positions(env):
    d = env.open("""\
int <h>helper(int a) { return a; }
struct String page() {
    int <v>n = <u>helper(1);
    return <div><p>{<e>n}</p></div>;
}
int bad() { return <bad>nope; }
""".replace("<div>", "<DIV>").replace("<p>", "<P>").replace("</p>", "</P>").replace("</div>", "</DIV>"), "page.scx")
    eq([x["range"]["start"]["line"] for x in d.diagnostics() if "nope" in x["message"]], [d.at["bad"]["line"]])
    eq(d.definition("u"), "h")
    eq(d.hover("v"), "int n")
    d.refuses("v", because=".scx")
    eq(env.server.request("textDocument/formatting", {"textDocument": {"uri": d.uri}})["result"], None)


@test
def queued_edits(env):
    # The first of two edits sent back to back isn't analyzed; a request
    # between them is still about its text.
    d = env.open("int a() { return 1; }\n")
    d.diagnostics()
    s, doc = env.server, {"uri": d.uri, "version": 2}
    s.next_id += 1
    s.send({"method": "textDocument/didChange", "params": {
                "textDocument": doc, "contentChanges": [{"text": "\nint b(int w) { return w; }\n"}]}},
           {"id": s.next_id, "method": "textDocument/hover", "params": {
               "textDocument": doc, "position": {"line": 1, "character": 22}}},
           {"method": "textDocument/didChange", "params": {
               "textDocument": doc, "contentChanges": [{"text": "int c() { return 3; }\n"}]}})
    eq(s.answer(s.next_id)["result"]["contents"]["value"], "```safec\nint w\n```")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    only = set(sys.argv[2:])
    failed = []
    for t, options in TESTS:
        if only and t.__name__ not in only:
            continue
        with tempfile.TemporaryDirectory() as dir:
            server = Server(sys.argv[1], options)
            try:
                t(Env(server, os.path.realpath(dir)))
                eq(server.close(), 0)
                print("ok    %s" % t.__name__)
            except Exception as e:
                failed.append(t.__name__)
                print("FAIL  %s: %s: %s" % (t.__name__, type(e).__name__, e))
            finally:
                server.proc.kill()
                server.proc.wait()
    print("%d failed" % len(failed) if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
