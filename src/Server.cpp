#include "Server.h"
#include <cctype>
#include "Transport.h"
#include "Protocol.h"
#include "Index.h"
#include "Formatter.h"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <fstream>
#include <sstream>

namespace lsp {

// ── Capability constants ──────────────────────────────────────────────────────
static constexpr int TEXT_SYNC_FULL = 1;

// ── run ──────────────────────────────────────────────────────────────────────
// Whether a later queued message replaces document 'uri' wholesale
// (full-sync didChange, or didClose), making an analysis of it now moot.
static bool superseded(const std::deque<json> &queue, const std::string &uri) {
    for (const auto &m : queue) {
        if (!m.contains("method") || !m["method"].is_string()) continue;
        const std::string &meth = m["method"].get_ref<const std::string &>();
        if (meth != "textDocument/didChange" && meth != "textDocument/didClose") continue;
        auto p = m.find("params");
        if (p == m.end() || !p->is_object()) continue;
        auto td = p->find("textDocument");
        if (td != p->end() && td->is_object() && td->value("uri", "") == uri) return true;
    }
    return false;
}

void Server::run() {
    std::deque<json> queue;
    while (true) {
        std::optional<json> msg;
        if (!queue.empty()) {
            msg = std::move(queue.front());
            queue.pop_front();
        } else {
            msg = readMessage();
        }
        if (!msg) {
            // EOF — exit cleanly
            break;
        }
        if (!msg->is_object()) continue;

        // An edit that the client has already followed with another one
        // isn't analyzed (an analysis can take a while on a big file; typing
        // shouldn't queue one per keystroke): its text is kept, so requests
        // in between see the newest text, and the newer edit publishes.
        if (msg->value("method", "") == "textDocument/didChange") {
            while (inputPending()) {
                auto next = readMessage();
                if (!next) break;
                queue.push_back(std::move(*next));
            }
            try {
                const auto &p = msg->at("params");
                std::string uri = p.at("textDocument").at("uri").get<std::string>();
                if (superseded(queue, uri) && !p.at("contentChanges").empty()) {
                    docs_[uri].uri  = uri;
                    docs_[uri].text = p.at("contentChanges").back().at("text").get<std::string>();
                    docs_[uri].stale = true;
                    continue;
                }
            } catch (...) {
                // Malformed: handled (and ignored) like any other below.
            }
        }

        // A malformed message (a missing field .at() throws on) is answered
        // with an error or, for a notification, dropped - not a crash.
        try {
            fileLines_.clear();
            // Every JSON-RPC message has a method
            if (!msg->contains("method")) continue;
            std::string method = (*msg)["method"].get<std::string>();

            // id may be absent (notifications)
            json id = msg->contains("id") ? (*msg)["id"] : json{};
            json params = msg->contains("params") ? (*msg)["params"] : json::object();

            // ── Requests (have id) ────────────────────────────────────────────────
            if (msg->contains("id")) {
                json response;
                if (method == "initialize") {
                    response = handleInitialize(id, params);
                } else if (method == "shutdown") {
                    response = handleShutdown(id);
                } else if (method == "textDocument/hover") {
                    response = handleHover(id, params);
                } else if (method == "textDocument/completion") {
                    response = handleCompletion(id, params);
                } else if (method == "textDocument/definition") {
                    response = handleDefinition(id, params);
                } else if (method == "textDocument/documentSymbol") {
                    response = handleDocumentSymbols(id, params);
                } else if (method == "textDocument/references") {
                    response = handleReferences(id, params);
                } else if (method == "textDocument/prepareRename") {
                    response = handlePrepareRename(id, params);
                } else if (method == "textDocument/rename") {
                    response = handleRename(id, params);
                } else if (method == "textDocument/signatureHelp") {
                    response = handleSignatureHelp(id, params);
                } else if (method == "textDocument/formatting") {
                    response = handleFormatting(id, params);
                } else {
                    response = makeError(id, -32601, "method not found: " + method);
                }
                writeMessage(response);
            } else {
                // ── Notifications (no id) ─────────────────────────────────────────
                if (method == "initialized") {
                    handleInitialized(params);
                } else if (method == "exit") {
                    handleExit();
                    return;
                } else if (method == "textDocument/didOpen") {
                    handleDidOpen(params);
                } else if (method == "textDocument/didChange") {
                    handleDidChange(params);
                } else if (method == "textDocument/didClose") {
                    handleDidClose(params);
                } else if (method == "textDocument/didSave") {
                    handleDidSave(params);
                }
            }
        } catch (const std::exception &e) {
            if (msg->contains("id") && msg->contains("method"))
                writeMessage(makeError((*msg)["id"], -32602, std::string("invalid params: ") + e.what()));
            continue;
        }
    }
}

// ── initialize ────────────────────────────────────────────────────────────────
json Server::handleInitialize(const json &id, const json &params) {
    // Let the client extend (not replace) the compiled-in stdlib include
    // path — e.g. a workspace using a different SafeC checkout than the
    // one this LSP binary was built against.
    if (params.contains("initializationOptions") && params["initializationOptions"].is_object()) {
        const auto &opts = params["initializationOptions"];
        auto strings = [&](const char *key, std::vector<std::string> &out) {
            if (opts.contains(key) && opts[key].is_array())
                for (const auto &v : opts[key])
                    if (v.is_string()) out.push_back(v.get<std::string>());
        };
        strings("includePaths", settings_.includeDirs);
        strings("features", settings_.features);
        strings("provides", settings_.provides);
        if (opts.contains("target") && opts["target"].is_string())
            settings_.target = opts["target"].get<std::string>();
        if (opts.contains("compatPreprocessor") && opts["compatPreprocessor"].is_boolean())
            settings_.compat = opts["compatPreprocessor"].get<bool>() ? 1 : 0;
        if (opts.contains("noDefaultFeatures") && opts["noDefaultFeatures"].is_boolean())
            settings_.noDefaultFeatures = opts["noDefaultFeatures"].get<bool>();
        if (opts.contains("defines") && opts["defines"].is_object())
            for (auto it = opts["defines"].begin(); it != opts["defines"].end(); ++it)
                settings_.defines[it.key()] = it.value().is_string()
                    ? it.value().get<std::string>() : it.value().dump();
    }
    json caps = {
        {"textDocumentSync", TEXT_SYNC_FULL},
        {"hoverProvider", true},
        {"completionProvider", {
            {"triggerCharacters", {".", ":"}},
            {"resolveProvider", false}
        }},
        {"definitionProvider", true},
        {"documentSymbolProvider", true},
        {"referencesProvider", true},
        {"renameProvider", {{"prepareProvider", true}}},
        {"signatureHelpProvider", {{"triggerCharacters", {"(", ","}}}},
        {"documentFormattingProvider", true}
    };
    json result = {
        {"capabilities", caps},
        {"serverInfo", {
            {"name", "sc-lsp"},
            {"version", SC_LSP_VERSION}
        }}
    };
    return makeResult(id, result);
}

void Server::handleInitialized(const json & /*params*/) {
    // Nothing to do — client confirmed initialization
}

// ── shutdown / exit ───────────────────────────────────────────────────────────
json Server::handleShutdown(const json &id) {
    shutdownRequested_ = true;
    return makeResult(id, json{});
}

void Server::handleExit() {
    // Will cause run() to return
}

// ── Document lifecycle ────────────────────────────────────────────────────────
void Server::handleDidOpen(const json &params) {
    auto &td  = params.at("textDocument");
    std::string uri  = td.at("uri").get<std::string>();
    std::string text = td.at("text").get<std::string>();
    analyzeAndPublish(uri, text);
}

void Server::handleDidChange(const json &params) {
    auto &td  = params.at("textDocument");
    std::string uri = td.at("uri").get<std::string>();
    // Full sync: take the last contentChange's text
    auto &changes = params.at("contentChanges");
    if (changes.empty()) return;
    std::string text = changes.back().at("text").get<std::string>();
    analyzeAndPublish(uri, text);
}

void Server::handleDidClose(const json &params) {
    std::string uri = params.at("textDocument").at("uri").get<std::string>();
    docs_.erase(uri);
    // Clear diagnostics for closed file
    publishDiagnostics(uri, {});
}

void Server::handleDidSave(const json &params) {
    // text may be included; if so re-analyze
    std::string uri = params.at("textDocument").at("uri").get<std::string>();
    if (params.contains("text")) {
        std::string text = params.at("text").get<std::string>();
        analyzeAndPublish(uri, text);
    } else if (docs_.count(uri)) {
        analyzeAndPublish(uri, docs_.at(uri).text);
    }
}

// ── Language features ─────────────────────────────────────────────────────────
json Server::handleHover(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeResult(id, json{});
    auto pos = fromClient(*doc, params);

    auto h = lsp::hover(doc->result, doc->text, pos.line, pos.character);
    if (!h) return makeResult(id, json{});
    h->range = toClient(doc->uri, h->range);
    return makeResult(id, h->toJson());
}

json Server::handleCompletion(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeResult(id, json::array());
    auto pos = fromClient(*doc, params);

    auto items = lsp::complete(doc->result, doc->text, pos.line, pos.character);
    json arr = json::array();
    for (auto &item : items) arr.push_back(item.toJson());
    return makeResult(id, arr);
}

json Server::handleDefinition(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeResult(id, json{});
    auto pos = fromClient(*doc, params);

    auto loc = lsp::definition(doc->result, doc->text, doc->uri, pos.line, pos.character);
    if (!loc) return makeResult(id, json{});
    return makeResult(id, toClient(*loc));
}

json Server::handleDocumentSymbols(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeResult(id, json::array());

    auto syms = lsp::documentSymbols(doc->result);
    json arr = json::array();
    for (auto &s : syms) {
        s.range          = toClient(doc->uri, s.range);
        s.selectionRange = toClient(doc->uri, s.selectionRange);
        arr.push_back(s.toJson());
    }
    return makeResult(id, arr);
}

json Server::handleReferences(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeResult(id, json::array());
    auto pos = fromClient(*doc, params);
    bool decls = true;
    if (params.contains("context") && params["context"].is_object())
        decls = params["context"].value("includeDeclaration", true);

    json arr = json::array();
    for (auto &loc : lsp::references(doc->result, doc->text, pos.line, pos.character, decls, othersThan(*doc)))
        arr.push_back(toClient(loc));
    return makeResult(id, arr);
}

// A request that can't be granted is an error with the reason, which the
// client shows; so is prepareRename, before the user has typed a new name.
static constexpr int REQUEST_FAILED = -32803;

json Server::handlePrepareRename(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeError(id, REQUEST_FAILED, "document is not open");
    auto pos = fromClient(*doc, params);

    auto r = lsp::renameAt(doc->result, pos.line, pos.character, "", othersThan(*doc));
    if (!r.error.empty()) return makeError(id, REQUEST_FAILED, r.error);
    return makeResult(id, {{"range", toClient(doc->uri, r.range).toJson()},
                           {"placeholder", doc->result.index->symbols[r.symbol].name}});
}

json Server::handleRename(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeError(id, REQUEST_FAILED, "document is not open");
    auto pos = fromClient(*doc, params);
    std::string newName = params.at("newName").get<std::string>();
    if (newName.empty()) return makeError(id, REQUEST_FAILED, "the new name is empty");

    auto r = lsp::renameAt(doc->result, pos.line, pos.character, newName, othersThan(*doc));
    if (!r.error.empty()) return makeError(id, REQUEST_FAILED, r.error);
    json edits = json::array();
    for (auto &e : r.edits) edits.push_back(TextEdit{toClient(doc->uri, e), newName}.toJson());
    return makeResult(id, {{"changes", {{doc->uri, edits}}}});
}

json Server::handleSignatureHelp(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc) return makeResult(id, json{});
    auto pos = fromClient(*doc, params);

    auto h = lsp::signatureHelp(doc->result, doc->text, pos.line, pos.character);
    return makeResult(id, h ? h->toJson() : json{});
}

// ── Helpers ───────────────────────────────────────────────────────────────────
// .scx (scx templating — see ScxTranspiler.h) is the one extension this
// otherwise extension-agnostic server treats specially: raw markup isn't
// valid SafeC syntax, so it has to be transpiled before analysis, then
// diagnostics/symbol positions remapped back to the .scx buffer's own
// coordinates (analyzeScx() does both). 'doc.text' still holds the
// *original* .scx text either way — hover/definition's wordUnder() runs
// against whatever the client actually has open, and now that
// doc.result's positions are back in that same buffer's coordinates,
// nothing downstream of this function needs to know .scx exists at all
// (but for the formatter, which only knows SafeC).
static bool hasExtension(const std::string &uri, const std::string &ext) {
    if (uri.size() < ext.size()) return false;
    return uri.compare(uri.size() - ext.size(), ext.size(), ext) == 0;
}

// The whole document through 'safeguard format''s formatter, with its
// options rather than the client's: the two have to agree on a file.
json Server::handleFormatting(const json &id, const json &params) {
    auto *doc = document(params);
    if (!doc || hasExtension(doc->uri, ".scx")) return makeResult(id, json{});
    json edits = json::array();
    std::string formatted = safeguard::Formatter().formatSource(doc->text);
    if (formatted != doc->text) {
        int lines = (int)std::count(doc->text.begin(), doc->text.end(), '\n');
        size_t last = doc->text.rfind('\n') + 1;   // 0 if there is none
        Range all{{0, 0}, {lines, (int)(doc->text.size() - last)}};
        edits.push_back(TextEdit{toClient(doc->uri, all), formatted}.toJson());
    }
    return makeResult(id, edits);
}

// The open document a request is about, analyzed as it is now; null if it
// isn't open.
DocumentState *Server::document(const json &params) {
    auto it = docs_.find(params.at("textDocument").at("uri").get<std::string>());
    if (it == docs_.end()) return nullptr;
    // An edit run() skipped analyzing: a position in this request is one in
    // the new text.
    if (it->second.stale) analyzeText(it->second);
    return &it->second;
}

std::vector<const AnalysisResult *> Server::othersThan(const DocumentState &doc) {
    std::vector<const AnalysisResult *> out;
    for (auto &d : docs_) {
        if (&d.second == &doc) continue;
        if (d.second.stale) analyzeText(d.second);
        out.push_back(&d.second.result);
    }
    return out;
}

// ── Columns ──────────────────────────────────────────────────────────────────
static std::vector<std::string> splitLines(const std::string &text) {
    std::vector<std::string> out;
    size_t from = 0;
    for (size_t nl; (nl = text.find('\n', from)) != std::string::npos; from = nl + 1)
        out.push_back(text.substr(from, nl - from));
    out.push_back(text.substr(from));
    return out;
}

// The length of the UTF-8 sequence 'c' starts, and what it is in UTF-16.
static int sequenceBytes(unsigned char c) { return c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1; }
static int sequenceUnits(unsigned char c) { return c >= 0xF0 ? 2 : 1; }

static int utf16ToByte(const std::string &line, int units) {
    size_t i = 0;
    for (int u = 0; i < line.size() && u < units; i += sequenceBytes(line[i])) u += sequenceUnits(line[i]);
    return (int)std::min(i, line.size());
}

static int byteToUtf16(const std::string &line, int bytes) {
    int u = 0;
    for (size_t i = 0; i < line.size() && (int)i < bytes; i += sequenceBytes(line[i])) u += sequenceUnits(line[i]);
    return u;
}

Position Server::fromClient(const DocumentState &doc, const json &params) {
    auto pos = Position::fromJson(params.at("position"));
    auto it = fileLines_.find(doc.uri);
    if (it == fileLines_.end()) it = fileLines_.emplace(doc.uri, splitLines(doc.text)).first;
    if (pos.line >= 0 && pos.line < (int)it->second.size())
        pos.character = utf16ToByte(it->second[pos.line], pos.character);
    return pos;
}

Range Server::toClient(const std::string &uri, const Range &range) {
    auto it = fileLines_.find(uri);
    if (it == fileLines_.end()) {
        auto d = docs_.find(uri);
        std::string text;
        if (d != docs_.end()) {
            text = d->second.text;
        } else {
            std::ifstream in(uriToPath(uri), std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            text = ss.str();
        }
        it = fileLines_.emplace(uri, splitLines(text)).first;
    }
    Range out = range;
    for (Position *p : {&out.start, &out.end})
        if (p->line >= 0 && p->line < (int)it->second.size())
            p->character = byteToUtf16(it->second[p->line], p->character);
    return out;
}

json Server::toClient(const Location &loc) { return Location{loc.uri, toClient(loc.uri, loc.range)}.toJson(); }

// ── Analysis ─────────────────────────────────────────────────────────────────
void Server::analyzeText(DocumentState &doc) {
    AnalysisOptions opts = optionsFor(uriToPath(doc.uri), settings_);
    doc.result = hasExtension(doc.uri, ".scx")
        ? lsp::analyzeScx(doc.uri, doc.text, opts)
        : lsp::analyze(doc.uri, doc.text, opts);
    doc.result.uri = doc.uri;
    doc.stale = false;
}

void Server::analyzeAndPublish(const std::string &uri, const std::string &text) {
    auto &doc  = docs_[uri];
    doc.uri    = uri;
    doc.text   = text;
    analyzeText(doc);
    publishDiagnostics(uri, doc.result.diagnostics);
}

void Server::publishDiagnostics(const std::string &uri,
                                const std::vector<Diagnostic> &diags) {
    json arr = json::array();
    for (auto d : diags) {
        d.range = toClient(uri, d.range);
        for (auto &r : d.related) r.location.range = toClient(r.location.uri, r.location.range);
        arr.push_back(d.toJson());
    }
    writeMessage(makeNotification("textDocument/publishDiagnostics",
                                 {{"uri", uri}, {"diagnostics", arr}}));
}

} // namespace lsp
