#pragma once
#include <string>
#include <unordered_map>
#include <vector>
#include "Analysis.h"
#include "nlohmann/json.hpp"

namespace lsp {

using json = nlohmann::json;

// Per-document state
struct DocumentState {
    std::string    uri;
    std::string    text;
    AnalysisResult result;
    bool           stale = false;   // 'text' is newer than 'result'
};

// LSP dispatcher — owns all document state and handles JSON-RPC messages.
class Server {
public:
    // Run the main event loop (reads from stdin, writes to stdout).
    void run();

private:
    // ── Request / notification handlers ──────────────────────────────────────
    json handleInitialize(const json &id, const json &params);
    void handleInitialized(const json &params);
    json handleShutdown(const json &id);
    void handleExit();

    void handleDidOpen(const json &params);
    void handleDidChange(const json &params);
    void handleDidClose(const json &params);
    void handleDidSave(const json &params);

    json handleHover(const json &id, const json &params);
    json handleCompletion(const json &id, const json &params);
    json handleDefinition(const json &id, const json &params);
    json handleDocumentSymbols(const json &id, const json &params);
    json handleReferences(const json &id, const json &params);
    json handlePrepareRename(const json &id, const json &params);
    json handleRename(const json &id, const json &params);
    json handleSignatureHelp(const json &id, const json &params);
    json handleFormatting(const json &id, const json &params);

    // ── Helpers ───────────────────────────────────────────────────────────────
    DocumentState *document(const json &params);
    std::vector<const AnalysisResult *> othersThan(const DocumentState &doc);
    void analyzeText(DocumentState &doc);
    void analyzeAndPublish(const std::string &uri, const std::string &text);
    void publishDiagnostics(const std::string &uri,
                            const std::vector<Diagnostic> &diags);

    // ── Columns: bytes in here, UTF-16 code units on the wire ─────────────────
    Position fromClient(const DocumentState &doc, const json &params);
    Range    toClient(const std::string &uri, const Range &range);
    json     toClient(const Location &loc);

    // ── State ─────────────────────────────────────────────────────────────────
    std::unordered_map<std::string, DocumentState> docs_;
    // Lines of the other files results have pointed into; emptied per message.
    std::unordered_map<std::string, std::vector<std::string>> fileLines_;
    bool shutdownRequested_ = false;
    // Workspace settings (initializationOptions, see ProjectConfig.h). The
    // SafeC root (for '#include <std/...>') isn't part of them: optionsFor()
    // finds it per analysis (safecRoot()), and includePaths only extends it.
    ServerSettings settings_;
};

} // namespace lsp
