#include <llvm/Support/CrashRecoveryContext.h>
#include <llvm/Support/thread.h>

#include "LspServer.h"
#include "LspTypes.h"
#include "LspSymbolIndex.h"
#include "JsonRpcLoop.h"
#include "LLVMBackend.h"
#include "MainListener.h"

#include <filesystem>
#include <format>
#include <fstream>
#include "platform/PlatformIo.h"
#include <iostream>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <atomic>
#include <csignal>
#include <deque>
#include <functional>
#include <limits>
#include <set>
#if defined(_WIN32)
#include <windows.h>
#endif
#include "platform/JsonCompat.h"

namespace {

constexpr std::string_view kFileUriPrefix = "file:///";

static int64_t ElapsedMs(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
}

// URI <-> file path conversion
std::string uriToFilePath(const std::string& uri)
{
    if (!uri.starts_with(kFileUriPrefix))
        return uri;
    // Keep the leading '/' after "file://": on POSIX it is the root of the
    // absolute path; on Windows it precedes the drive letter and is stripped below.
    // (Consuming all three slashes would turn "/Users/x" into a relative "Users/x".)
    std::string path = uri.substr(kFileUriPrefix.size() - 1);
    std::string result;
    for (size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == '%' && i + 2 < path.size())
        {
            char hex[3] = { path[i+1], path[i+2], '\0' };
            result += static_cast<char>(std::strtol(hex, nullptr, 16));
            i += 2;
        }
        else
            result += path[i];
    }
#ifdef _WIN32
    // "/C:/foo/bar" -> "C:\foo\bar": drop the leading slash before the drive letter,
    // then use backslash separators. POSIX paths keep '/' and their leading slash.
    if (result.size() >= 3 && result[0] == '/' &&
        std::isalpha((unsigned char)result[1]) && result[2] == ':')
        result.erase(0, 1);
    for (char& c : result)
        if (c == '/') c = '\\';
#endif
    return result;
}

std::string filePathToUri(const std::string& path)
{
    std::string body;
    for (char c : path)
    {
        if (c == '\\') body += '/';
        else if (c == ':') body += "%3A";
        else body += c;
    }
    // Exactly three slashes must follow "file:". A POSIX path already starts with
    // '/', so "file://" + "/Users/x" == "file:///Users/x". A Windows drive path
    // ("C:\...") does not, so it needs the explicit third slash.
    if (!body.empty() && body[0] == '/')
        return "file://" + body;
    return std::string(kFileUriPrefix) + body;
}

static bool isWordChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// Return the text of a single line (0-based) from document text.
static std::string getLineText(const std::string& text, int line)
{
    int cur = 0;
    size_t lineStart = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '\n')
        {
            if (cur == line)
                return text.substr(lineStart, i - lineStart);
            cur++;
            lineStart = i + 1;
        }
    }
    return cur == line ? text.substr(lineStart) : std::string{};
}

// If the given line is an import statement, return the quoted filename; else return "".
static std::string extractImportFilename(const std::string& text, int line)
{
    std::string ln = getLineText(text, line);
    size_t i = 0;
    while (i < ln.size() && std::isspace((unsigned char)ln[i])) i++;
    if (ln.compare(i, 6, "import") != 0) return {};
    i += 6;
    while (i < ln.size() && std::isspace((unsigned char)ln[i])) i++;
    if (i >= ln.size() || ln[i] != '"') return {};
    i++;
    size_t start = i;
    while (i < ln.size() && ln[i] != '"') i++;
    if (i >= ln.size()) return {};
    return ln.substr(start, i - start);
}

// Resolve an import filename using the same search order as CompileImportedFile.
static std::string resolveImportPath(const std::string& sourceFilePath,
                                     const std::string& importFilename,
                                     const std::vector<std::string>& importSearchDirs,
                                     const std::string& runtimeDir)
{
    auto tryCanonical = [](const std::filesystem::path& p) -> std::string {
        std::error_code ec;
        auto c = std::filesystem::canonical(p.lexically_normal(), ec);
        return ec ? std::string{} : c.string();
    };
    if (!sourceFilePath.empty())
    {
        auto r = tryCanonical(std::filesystem::path(sourceFilePath).parent_path() / importFilename);
        if (!r.empty()) return r;
    }
    // Search the -i dirs in order; first match wins.
    for (const auto& dir : importSearchDirs)
    {
        if (dir.empty()) continue;
        auto r = tryCanonical(std::filesystem::path(dir) / importFilename);
        if (!r.empty()) return r;
    }
    if (!runtimeDir.empty())
    {
        auto r = tryCanonical(std::filesystem::path(runtimeDir) / "core" / importFilename);
        if (!r.empty()) return r;
    }
    return {};
}

// Count identifier occurrences across the document, skipping comments and string/char
// literals so a name mentioned only in a comment never counts as a "use". This is the
// use-set for the unused-code check: a declared name whose count is <= 1 (only the
// declaration itself) is unreferenced. Same-named declarations in sibling scopes inflate
// the count, which can only suppress a hint - never produce a false positive.
std::unordered_map<std::string, int> scanIdentifierOccurrences(const std::string& text)
{
    std::unordered_map<std::string, int> counts;
    auto isWordStart = [](char c) { return std::isalpha((unsigned char)c) || c == '_'; };

    size_t i = 0, n = text.size();
    while (i < n)
    {
        char c = text[i];
        // Comments
        if (c == '/' && i + 1 < n && text[i + 1] == '/')
        {
            i += 2;
            while (i < n && text[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && text[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) i++;
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (c == 'r')
        {
            size_t afterRaw = i;
            if (SkipRawStringSpelling(text, afterRaw))
            {
                i = afterRaw;
                continue;
            }
        }
        // String / char literals
        if (c == '"' || c == '\'')
        {
            char quote = c;
            i++;
            while (i < n && text[i] != quote)
            {
                if (text[i] == '\\') i++;  // skip escaped char
                i++;
            }
            i++;  // closing quote
            continue;
        }
        // Identifier
        if (isWordStart(c))
        {
            size_t start = i;
            while (i < n && isWordChar(text[i])) i++;
            counts[text.substr(start, i - start)]++;
            continue;
        }
        i++;
    }
    return counts;
}

// Extract the word (identifier) at a given 0-based line/character position in text.
std::string extractWordAt(const std::string& text, int line, int character)
{
    std::string lineText = getLineText(text, line);
    size_t col = static_cast<size_t>(character);
    if (col >= lineText.size()) return {};
    size_t start = col;
    while (start > 0 && isWordChar(lineText[start - 1])) start--;
    size_t end = col;
    while (end < lineText.size() && isWordChar(lineText[end])) end++;
    return lineText.substr(start, end - start);
}

// Extract the identifier before a '.' at the given position, plus any partial identifier after it.
// Returns {"", ""} if the character before the cursor (or before any partial word) is not '.'.
std::pair<std::string, std::string> extractReceiverAt(const std::string& text, int line, int character)
{
    std::string lineText = getLineText(text, line);
    size_t col = static_cast<size_t>(character) < lineText.size() ? static_cast<size_t>(character) : lineText.size();

    // Scan backward over any partial identifier typed after the dot
    size_t partialStart = col;
    while (partialStart > 0 && isWordChar(lineText[partialStart - 1]))
        partialStart--;
    std::string partial = lineText.substr(partialStart, col - partialStart);

    // Expect a '.' or '->' member-access operator immediately before the partial.
    size_t recvEnd;
    if (partialStart >= 1 && lineText[partialStart - 1] == '.')
        recvEnd = partialStart - 1;
    else if (partialStart >= 2 && lineText[partialStart - 2] == '-' && lineText[partialStart - 1] == '>')
        recvEnd = partialStart - 2;
    else
        return {"", ""};

    // Scan backward over the receiver: a chain of identifier/subscript atoms joined
    // by '.' or '->' (e.g. "g_spheres[0]", "wctx->qNormal", "os.windows"). A trailing
    // "[...]" subscript on an atom is absorbed so element accesses resolve.
    size_t recvStart = recvEnd;
    for (;;)
    {
        size_t p = recvStart;
        // Absorb trailing balanced "[...]" subscripts on this atom.
        while (p > 0 && lineText[p - 1] == ']')
        {
            int depth = 0;
            do {
                --p;
                if (lineText[p] == ']') ++depth;
                else if (lineText[p] == '[') --depth;
            } while (p > 0 && depth > 0);
            if (depth != 0) return {"", ""};
        }
        // Absorb the atom's identifier.
        size_t w = p;
        while (w > 0 && isWordChar(lineText[w - 1])) --w;
        if (w == p) break;            // no identifier -> stop
        recvStart = w;
        // Continue to a preceding atom across a '.' or '->' separator, but only if a
        // plausible atom (identifier or subscript close) precedes the separator.
        size_t sepEnd;
        if (recvStart >= 1 && lineText[recvStart - 1] == '.') sepEnd = recvStart - 1;
        else if (recvStart >= 2 && lineText[recvStart - 1] == '>' && lineText[recvStart - 2] == '-') sepEnd = recvStart - 2;
        else break;
        if (sepEnd == 0) break;
        char pc = lineText[sepEnd - 1];
        if (pc != ']' && !isWordChar(pc)) break;
        recvStart = sepEnd;
    }
    if (recvStart == recvEnd) return {"", ""};

    return {lineText.substr(recvStart, recvEnd - recvStart), partial};
}

// Name of the struct/class/interface whose body encloses the cursor, or "" if the
// cursor is not inside a type body. Used to resolve bare member references made via
// implicit 'this' inside a method. Brace-tracks the text up to the cursor, skipping
// comments and string/char literals so braces inside them do not corrupt the stack.
inline std::string findEnclosingTypeName(const std::string& text, int line, int character)
{
    size_t offset = 0;
    int curLine = 0;
    while (curLine < line && offset < text.size())
    {
        if (text[offset] == '\n') ++curLine;
        ++offset;
    }
    offset += static_cast<size_t>(character);
    if (offset > text.size()) offset = text.size();

    std::vector<std::string> stack;   // type name (or "") for each open brace
    std::string pending;              // candidate name awaiting its '{'
    std::string word;
    bool expectName = false;          // saw struct/class/interface; next word is the name
    auto flushWord = [&]() {
        if (word.empty()) return;
        if (word == "struct" || word == "class" || word == "interface")
        {
            expectName = true;
            pending.clear();
        }
        else if (expectName)
        {
            pending = word;
            expectName = false;
        }
        word.clear();
    };

    for (size_t i = 0; i < offset; ++i)
    {
        char c = text[i];
        if (c == '/' && i + 1 < offset && text[i + 1] == '/')
        {
            flushWord();
            while (i < offset && text[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < offset && text[i + 1] == '*')
        {
            flushWord();
            i += 2;
            while (i + 1 < offset && !(text[i] == '*' && text[i + 1] == '/')) ++i;
            ++i;
            continue;
        }
        if (c == 'r')
        {
            size_t afterRaw = i;
            if (SkipRawStringSpelling(text, afterRaw))
            {
                flushWord();
                i = afterRaw;
                continue;
            }
        }
        if (c == '"' || c == '\'')
        {
            flushWord();
            char quote = c;
            ++i;
            while (i < offset && text[i] != quote)
            {
                if (text[i] == '\\') ++i;
                ++i;
            }
            continue;
        }
        if (isWordChar(c)) { word.push_back(c); continue; }

        flushWord();
        if (c == '{') { stack.push_back(pending); pending.clear(); expectName = false; }
        else if (c == '}') { if (!stack.empty()) stack.pop_back(); pending.clear(); }
        else if (c == ';') { pending.clear(); expectName = false; }
    }

    // The named types open at the cursor, outermost first ("Outer.Inner"), so a nested member
    // resolves under its full name.
    std::string path;
    for (const auto& name : stack)
        if (!name.empty()) path += (path.empty() ? "" : ".") + name;
    return path;
}

std::string findEnclosingNamespaceName(const std::string& text, int line, int character)
{
    size_t offset = 0;
    int curLine = 0;
    while (curLine < line && offset < text.size())
    {
        if (text[offset] == '\n') ++curLine;
        ++offset;
    }
    offset += static_cast<size_t>(character);
    if (offset > text.size()) offset = text.size();

    std::vector<bool> namespaceBraces;
    std::vector<std::string> priorNamespaces;
    std::string currentNamespace;
    std::string pendingNamespace;
    std::string word;
    bool expectNamespaceName = false;
    bool collectingNamespaceName = false;
    auto flushWord = [&]() {
        if (word.empty()) return;
        if (word == "namespace")
        {
            expectNamespaceName = true;
            collectingNamespaceName = false;
            pendingNamespace.clear();
        }
        else if (expectNamespaceName)
        {
            pendingNamespace = word;
            expectNamespaceName = false;
            collectingNamespaceName = true;
        }
        else if (collectingNamespaceName)
            pendingNamespace += word;
        word.clear();
    };

    for (size_t i = 0; i < offset; ++i)
    {
        const char c = text[i];
        if (c == '/' && i + 1 < offset && text[i + 1] == '/')
        {
            flushWord();
            while (i < offset && text[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < offset && text[i + 1] == '*')
        {
            flushWord();
            i += 2;
            while (i + 1 < offset && !(text[i] == '*' && text[i + 1] == '/')) ++i;
            ++i;
            continue;
        }
        if (c == 'r')
        {
            size_t afterRaw = i;
            if (SkipRawStringSpelling(text, afterRaw))
            {
                flushWord();
                i = afterRaw;
                continue;
            }
        }
        if (c == '"' || c == '\'')
        {
            flushWord();
            const char quote = c;
            ++i;
            while (i < offset && text[i] != quote)
            {
                if (text[i] == '\\') ++i;
                ++i;
            }
            continue;
        }
        if (isWordChar(c)) { word.push_back(c); continue; }

        flushWord();
        if (c == '.' && collectingNamespaceName)
            pendingNamespace += '.';
        else if (c == '{')
        {
            const bool opensNamespace = collectingNamespaceName && !pendingNamespace.empty();
            namespaceBraces.push_back(opensNamespace);
            if (opensNamespace)
            {
                priorNamespaces.push_back(currentNamespace);
                currentNamespace += currentNamespace.empty() ? pendingNamespace : "." + pendingNamespace;
            }
            pendingNamespace.clear();
            collectingNamespaceName = false;
            expectNamespaceName = false;
        }
        else if (c == '}')
        {
            if (!namespaceBraces.empty())
            {
                if (namespaceBraces.back())
                {
                    currentNamespace = std::move(priorNamespaces.back());
                    priorNamespaces.pop_back();
                }
                namespaceBraces.pop_back();
            }
            pendingNamespace.clear();
            collectingNamespaceName = false;
            expectNamespaceName = false;
        }
        else if (c == ';' || c == '=')
        {
            pendingNamespace.clear();
            collectingNamespaceName = false;
            expectNamespaceName = false;
        }
        else if (!std::isspace(static_cast<unsigned char>(c)) && collectingNamespaceName)
        {
            pendingNamespace.clear();
            collectingNamespaceName = false;
        }
    }
    return currentNamespace;
}

struct OpenDocument
{
    std::string uri;
    std::string filePath;
    std::string text;
};

// Analysis worker stack size. The compiler walks ANTLR parse trees by recursive descent
// (ParseTreeWalker -> MainListener -> nested CompileImportedFile -> ForwardRefScanner), so
// peak stack scales with parse-tree depth and import nesting. A std::thread gets the platform
// default - only 512 KB on macOS and 1 MB on Windows - which the deeper example/ui sources
// exhaust, faulting the guard page. The CLI compiles on the main thread (8 MB) and never hit
// this. 16 MB is reserved address space, committed only as touched. Windows workers get 64 MB
// (the CLI reserves 256 MB via /STACK in CMakeLists.txt): MSVC frames cost far more per level.
#if defined(_WIN32)
constexpr unsigned kDefaultAnalysisStackBytes = 64u * 1024 * 1024;
#else
constexpr unsigned kDefaultAnalysisStackBytes = 16u * 1024 * 1024;
#endif

// CFLAT_LSP_STACK_KB overrides the worker stack size, for reproducing/bisecting stack
// exhaustion (mirrors CFLAT_LSP_POOL_SIZE). 0 or unset means the default above.
unsigned AnalysisStackBytes()
{
    size_t envLen = 0;
    char envBuf[16] = {};
    if (getenv_s(&envLen, envBuf, sizeof(envBuf), "CFLAT_LSP_STACK_KB") == 0 && envLen > 0)
    {
        int kb = std::atoi(envBuf);
        if (kb > 0) return (unsigned)kb * 1024u;
    }
    return kDefaultAnalysisStackBytes;
}

// Human-readable cause for a CrashRecoveryContext failure. RetCode is the POSIX signal
// number, or the SEH exception code on Windows.
std::string DescribeCrash(int retCode)
{
#if defined(_WIN32)
    const char* name = nullptr;
    switch ((unsigned)retCode)
    {
        case 0xC00000FDu: name = "stack overflow";                  break;
        case 0xC0000005u: name = "access violation";                break;
        case 0xC000001Du: name = "illegal instruction";             break;
        case 0xC0000094u: name = "integer divide by zero";          break;
        case 0xC0000374u: name = "heap corruption";                 break;
        case 0x80000003u: name = "breakpoint / assertion";          break;
        default: break;
    }
    if (name)
        return std::format("{} (exception 0x{:08X})", name, (unsigned)retCode);
    return std::format("exception 0x{:08X}", (unsigned)retCode);
#else
    // CrashRecoveryContext reports a POSIX crash as 128 + signal (see its isCrash()).
    int sig = retCode > 128 ? retCode - 128 : retCode;
    const char* name = nullptr;
    switch (sig)
    {
        case SIGSEGV: name = "SIGSEGV (segmentation fault - bad pointer or stack exhaustion)"; break;
        case SIGBUS:  name = "SIGBUS (bus error - bad address or stack exhaustion)";           break;
        case SIGILL:  name = "SIGILL (illegal instruction)";                                   break;
        case SIGFPE:  name = "SIGFPE (arithmetic fault)";                                      break;
        case SIGABRT: name = "SIGABRT (abort - failed assertion or llvm_unreachable)";         break;
        case SIGTRAP: name = "SIGTRAP (trap)";                                                 break;
        default: break;
    }
    if (name)
        return std::format("{}, worker stack {} KB", name, AnalysisStackBytes() / 1024);
    return std::format("signal {}, worker stack {} KB", sig, AnalysisStackBytes() / 1024);
#endif
}

std::string SanitizeTraceDocumentName(std::string name)
{
    for (char& c : name)
        if (!std::isalnum((unsigned char)c) && c != '_' && c != '-') c = '_';
    if (name.empty()) name = "document";
    if (name.size() > 80) name.resize(80);
    return name;
}

class LspTraceGuard
{
public:
    explicit LspTraceGuard(std::function<void(bool)> finish) : finish_(std::move(finish)) {}
    ~LspTraceGuard() { Finish(true); }

    void Finish(bool writeFile)
    {
        if (!finish_) return;
        auto finish = std::move(finish_);
        finish(writeFile);
    }

private:
    std::function<void(bool)> finish_;
};

struct ViewTimings
{
    int64_t analyzeMs = 0;
    int64_t emitMs = 0;
    int64_t totalMs = 0;
    bool incremental = false;
};

class LspServer
{
public:
    LspServer(int protocolFd, const std::string& runtimeDir, const std::vector<std::string>& importDirs, bool verbose,
              unsigned int poolSizeOverride = 0, bool ftimeTrace = false,
              bool cppStrictNoexcept = false, std::string cppStandard = "c++20")
        : loop_(protocolFd, verbose)
        , runtimeDir_(runtimeDir)
        , importSearchDirs_(importDirs)
        , verbose_(verbose)
        , cppStrictNoexcept_(cppStrictNoexcept)
        , cppStandard_(std::move(cppStandard))
        , timeTraceEnabled_(ftimeTrace)
        , currentIndex_(std::make_shared<LspSymbolIndex>())
    {
        if (timeTraceEnabled_)
        {
            std::error_code traceEc;
            traceDirectory_ = std::filesystem::temp_directory_path(traceEc) / "cflat-lsp-traces";
            if (traceEc || traceDirectory_.empty())
                traceDirectory_ = std::filesystem::path(runtimeDir_) / "cflat-lsp-traces";
            std::filesystem::create_directories(traceDirectory_, traceEc);
            if (traceEc)
            {
                std::cerr << std::format("[lsp] cannot create time trace directory '{}': {}\n",
                                         traceDirectory_.string(), traceEc.message());
                timeTraceEnabled_ = false;
            }
        }

        // CFLAT_LOCALE outranks the client's UI language; without it the pool starts
        // on en and switches in ApplyClientLocale when initialize arrives.
        if (const char* envLocale = std::getenv("CFLAT_LOCALE"); envLocale && *envLocale)
        {
            diagnosticLocale_ = envLocale;
            localeFromEnvironment_ = true;
        }

        // Backend pool sized to hardware_concurrency. Each backend owns its own
        // LLVMContext/Module so multiple analyses can run in parallel.
        unsigned int hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 1;
        poolSize_ = hw;
        // CFLAT_LSP_POOL_SIZE overrides for diagnostics/testing.
        size_t envLen = 0;
        char envBuf[16] = {};
        if (getenv_s(&envLen, envBuf, sizeof(envBuf), "CFLAT_LSP_POOL_SIZE") == 0 && envLen > 0)
        {
            int v = std::atoi(envBuf);
            if (v > 0) poolSize_ = (unsigned int)v;
        }
        // The --lsp-pool-size switch takes precedence over the env var.
        if (poolSizeOverride > 0)
            poolSize_ = poolSizeOverride;
        backendPool_.reserve(poolSize_);
        backendAnalyzed_.resize(poolSize_, false);
        analysisRecords_.resize(poolSize_);
        for (unsigned int i = 0; i < poolSize_; ++i)
        {
            auto b = std::make_unique<LLVMBackend>();
            b->SetRuntimeDir(runtimeDir_);
            b->SetVerbose(verbose_);
            b->SetCppStandard(cppStandard_);
            ApplyLocale(*b);
            backendPool_.push_back(std::move(b));
            freeBackends_.push_back(i);
        }

        // Worker pool - one thread per backend slot. llvm::thread (not std::thread) so the
        // stack size is explicit: the analysis recursion needs far more than the platform
        // default a std::thread would get. See kDefaultAnalysisStackBytes.
        const unsigned stackBytes = AnalysisStackBytes();
        const std::optional<unsigned> stackArg(stackBytes);  // picks the stack-size ctor
        workers_.reserve(poolSize_);
        for (unsigned int i = 0; i < poolSize_; ++i)
            workers_.emplace_back(stackArg, [this] { WorkerLoop(); });

        if (verbose_)
            std::cerr << std::format("[lsp] backend pool size: {}, worker stack: {} KB\n",
                                     poolSize_, stackBytes / 1024);
    }

    ~LspServer()
    {
        {
            std::unique_lock<std::mutex> lock(debounceMutex_);
            stopDebounce_ = true;
            debounceCV_.notify_all();
        }
        if (debounceThread_.joinable())
            debounceThread_.join();

        {
            std::lock_guard<std::mutex> lock(jobMutex_);
            stopWorkers_ = true;
            jobCV_.notify_all();
        }
        for (auto& t : workers_)
            if (t.joinable()) t.join();
    }

    void Run()
    {
        loop_.Run([this](const nlohmann::json& msg) { HandleMessage(msg); });
    }

private:
    void HandleMessage(const nlohmann::json& msg)
    {
        std::string method = msg.value("method", "");
        if (method.empty()) return;

        std::optional<nlohmann::json> id;
        if (msg.contains("id") && !msg["id"].is_null())
            id = msg["id"];

        if (method == "initialize")
            HandleInitialize(msg, id);
        else if (method == "initialized")
            {}  // no-op notification
        else if (method == "textDocument/didOpen")
            HandleDidOpen(msg);
        else if (method == "textDocument/didChange")
            HandleDidChange(msg);
        else if (method == "textDocument/didSave")
            HandleDidSave(msg);
        else if (method == "textDocument/didClose")
            HandleDidClose(msg);
        else if (method == "textDocument/hover")
            HandleHover(msg, id);
        else if (method == "textDocument/definition")
            HandleDefinition(msg, id);
        else if (method == "textDocument/completion")
            HandleCompletion(msg, id);
        else if (method == "textDocument/signatureHelp")
            HandleSignatureHelp(msg, id);
        else if (method == "textDocument/documentSymbol")
            HandleDocumentSymbol(msg, id);
        else if (method == "workspace/symbol")
            HandleWorkspaceSymbol(msg, id);
        else if (method == "cflat/runDiagnostics")
            HandleRunDiagnostics(msg);
        else if (method == "cflat/viewAssembly")
            HandleViewAssembly(msg, id);
        else if (method == "cflat/optimizationInfo")
            HandleOptimizationInfo(msg, id);
        else if (method == "shutdown")
        {
            shutdownReceived_ = true;
            SendResponse(id, nullptr);
        }
        else if (method == "exit")
            {}  // handled by loop exit condition
        else if (id)
        {
            // Unknown request - send method-not-found error
            nlohmann::json err = {
                {"code", -32601},
                {"message", "Method not found: " + method}
            };
            nlohmann::json resp = {
                {"jsonrpc", "2.0"},
                {"id", *id},
                {"error", std::move(err)}
            };
            loop_.Send(std::move(resp));
        }
    }

    // The client's UI language arrives as initialize.params.locale (LSP 3.16+).
    // CFLAT_LOCALE stays authoritative when set, so an explicit override wins.
    void ApplyClientLocale(const nlohmann::json& msg)
    {
        if (localeFromEnvironment_)
            return;
        if (!msg.contains("params") || !msg["params"].is_object())
            return;
        const auto& params = msg["params"];
        std::string clientTag;
        if (params.contains("locale") && params["locale"].is_string())
            clientTag = params["locale"].get<std::string>();
        else if (params.contains("initializationOptions")
                 && params["initializationOptions"].is_object()
                 && params["initializationOptions"].contains("locale")
                 && params["initializationOptions"]["locale"].is_string())
            clientTag = params["initializationOptions"]["locale"].get<std::string>();
        if (clientTag.empty())
            return;

        const std::string resolved =
            DiagnosticLocalization::ResolveClientLocale(clientTag, LocaleDirectory());
        if (verbose_)
            std::cerr << std::format("[lsp] client locale '{}' -> catalog '{}'\n",
                                     clientTag, resolved);
        if (resolved == diagnosticLocale_)
            return;

        diagnosticLocale_ = resolved;

        // Reserve every slot before touching the backends: backendMutex_ guards the
        // free list, not a backend a worker is analyzing with.
        std::vector<size_t> reserved;
        {
            std::unique_lock<std::mutex> lock(backendMutex_);
            backendCV_.wait(lock, [&] { return freeBackends_.size() == backendPool_.size(); });
            reserved.swap(freeBackends_);
        }
        for (size_t slot : reserved)
            if (backendPool_[slot])
                ApplyLocale(*backendPool_[slot]);
        {
            std::lock_guard<std::mutex> lock(backendMutex_);
            freeBackends_ = std::move(reserved);
        }
        backendCV_.notify_all();
    }

    void HandleInitialize(const nlohmann::json& msg, const std::optional<nlohmann::json>& id)
    {
        ApplyClientLocale(msg);

        nlohmann::json result = {
            {"capabilities", {
                {"textDocumentSync", 1},  // 1 = Full sync
                {"hoverProvider", true},
                {"definitionProvider", true},
                {"completionProvider", {
                    {"triggerCharacters", {".", ">", ":", "#"}}
                }},
                {"signatureHelpProvider", {
                    {"triggerCharacters", {"(", ","}}
                }},
                {"documentSymbolProvider", true},
                {"workspaceSymbolProvider", true}
                // Unused-code hints are pushed as diagnostics carrying the Unnecessary
                // tag (see PublishDiagnostics); the client renders those faded with no
                // extra server capability required.
            }},
            {"serverInfo", {
                {"name", "cflat LSP"},
                {"version", "1.0"}
            }}
        };
        SendResponse(id, std::move(result));
    }

    void HandleDidOpen(const nlohmann::json& msg)
    {
        const auto* params = GetParams(msg);
        if (!params) return;
        if (!params->contains("textDocument") || !(*params)["textDocument"].is_object()) return;
        const auto& textDoc = (*params)["textDocument"];

        OpenDocument doc;
        doc.uri      = textDoc.value("uri",  "");
        doc.filePath = uriToFilePath(doc.uri);
        doc.text     = textDoc.value("text", "");
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            docs_[doc.uri] = doc;
        }
        ScheduleAnalysis(doc.uri, doc.filePath, doc.text, /*immediate=*/true);
    }

    void HandleDidChange(const nlohmann::json& msg)
    {
        const auto* params = GetParams(msg);
        if (!params) return;
        if (!params->contains("textDocument") || !(*params)["textDocument"].is_object()) return;

        std::string uri = (*params)["textDocument"].value("uri", "");
        std::string text;
        if (params->contains("contentChanges") && (*params)["contentChanges"].is_array())
        {
            // Full sync: use last change
            for (const auto& change : (*params)["contentChanges"])
                if (change.is_object())
                    text = change.value("text", "");
        }

        std::string filePath;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
            {
                it->second.text = text;
                filePath = it->second.filePath;
            }
        }
        ScheduleAnalysis(uri, filePath, text, /*immediate=*/false);
    }

    void HandleDidSave(const nlohmann::json& msg)
    {
        const auto* params = GetParams(msg);
        if (!params) return;
        if (!params->contains("textDocument") || !(*params)["textDocument"].is_object()) return;

        std::string uri = (*params)["textDocument"].value("uri", "");
        std::string text;
        std::string filePath;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
            {
                text     = it->second.text;
                filePath = it->second.filePath;
            }
        }
        if (!filePath.empty())
            ScheduleAnalysis(uri, filePath, text, /*immediate=*/true);
    }

    void HandleDidClose(const nlohmann::json& msg)
    {
        const auto* params = GetParams(msg);
        if (!params) return;
        if (!params->contains("textDocument") || !(*params)["textDocument"].is_object()) return;

        std::string uri = (*params)["textDocument"].value("uri", "");
        {
            std::lock_guard<std::mutex> lock(viewUrisMutex_);
            viewUris_.erase(uri);
        }
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            docs_.erase(uri);
        }
        PublishDiagnostics(uri, {});
    }

    // Returns a pointer to msg["params"] if it exists and is an object, else nullptr.
    static const nlohmann::json* GetParams(const nlohmann::json& msg)
    {
        if (!msg.contains("params") || !msg["params"].is_object()) return nullptr;
        return &msg["params"];
    }

    static void ExtractTextDocPosition(const nlohmann::json& params, std::string& uri, int& line, int& character)
    {
        if (params.contains("textDocument") && params["textDocument"].is_object())
            uri = params["textDocument"].value("uri", "");
        if (params.contains("position") && params["position"].is_object())
        {
            line      = params["position"].value("line",      0);
            character = params["position"].value("character", 0);
        }
    }

    // Wrap a signature in a cflat fenced code block so VS Code colorizes it with
    // the extension's TextMate grammar (and so '*'/'_' in the signature are not
    // eaten by markdown emphasis). Doc-comment prose stays outside the fence.
    static std::string CodeFence(const std::string& sig)
    {
        return "```cflat\n" + sig + "\n```";
    }

    // Count top-level, comma-separated items from an opening bracket at index 'open'
    // to its matching close. Returns 0 for an empty pair, -1 if unbalanced. Skips
    // string/char literals and tracks () [] {} (and, when wantAngles, <>) nesting.
    static int CountItemsFromOpen(const std::string& s, size_t open, bool wantAngles)
    {
        int depth = 0, count = 0;
        bool sawItem = false;
        for (size_t i = open; i < s.size(); ++i)
        {
            char c = s[i];
            if (c == 'r')
            {
                size_t afterRaw = i;
                if (SkipRawStringSpelling(s, afterRaw))
                {
                    sawItem = true;
                    i = afterRaw - 1;
                    continue;
                }
            }
            if (c == '"' || c == '\'')
            {
                char q = c;
                for (++i; i < s.size() && s[i] != q; ++i)
                    if (s[i] == '\\') ++i;
                sawItem = true;
                continue;
            }
            if (c == '(' || c == '[' || c == '{' || (wantAngles && c == '<'))
            { ++depth; if (depth > 1) sawItem = true; continue; }
            if (c == ')' || c == ']' || c == '}' || (wantAngles && c == '>'))
            {
                --depth;
                if (depth == 0 && (c == ')' || c == ']' || c == '}'))
                    return (count == 0 && !sawItem) ? 0 : count + 1;
                continue;
            }
            if (depth == 1)
            {
                if (c == ',') { ++count; continue; }
                if (!std::isspace((unsigned char)c)) sawItem = true;
            }
        }
        return -1;
    }

    // Number of arguments in the call immediately following the word at the cursor,
    // or -1 if the cursor word is not followed by a '(' call.
    static int CountCallArgsAtCursor(const std::string& text, int line, int character)
    {
        size_t off = 0;
        for (int cur = 0; cur < line && off < text.size(); ++off)
            if (text[off] == '\n') ++cur;
        off += (size_t)(character < 0 ? 0 : character);
        if (off > text.size()) off = text.size();
        while (off < text.size() && isWordChar(text[off])) ++off;
        while (off < text.size() && (text[off] == ' ' || text[off] == '\t')) ++off;
        if (off >= text.size() || text[off] != '(') return -1;
        return CountItemsFromOpen(text, off, /*wantAngles=*/false);
    }

    // Number of parameters declared in a signature like "ret name(T a, U b)".
    // Angle brackets are tracked so commas inside generics (e.g. dictionary<K, V>)
    // are not counted as separators. Returns -1 if the signature has no '('.
    static int SigParamCount(const std::string& sig)
    {
        size_t open = sig.find('(');
        if (open == std::string::npos) return -1;
        return CountItemsFromOpen(sig, open, /*wantAngles=*/true);
    }

    void HandleHover(const nlohmann::json& msg, const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        if (!params) { SendResponse(id, nullptr); return; }

        std::string uri;
        int line = 0, character = 0;
        ExtractTextDocPosition(*params, uri, line, character);

        std::string text;
        std::string filePath;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
            {
                text = it->second.text;
                filePath = it->second.filePath;
            }
        }

        std::string word = extractWordAt(text, line, character);
        auto index = GetCurrentIndex();
        std::string receiver;
        const SymbolDef* def = index->LookupResolvedCall(filePath, line + 1, character, word);
        if (!def && extractReceiverAt(text, line, character).first.empty() && !word.empty()
            && !LocalInScope(index.get(), filePath, line, word))
            def = ResolveImplicitThisMember(index.get(), text, line, character, word);
        if (!def)
            def = ResolveQualifiedSymbol(index.get(), text, line, character, word, receiver);

        std::string value;
        if (!def && !word.empty() && receiver.empty())
        {
            // A local/parameter takes precedence over an implicit-this field.
            // Locals live in the variable table, not the symbol table, so a plain
            // Lookup misses them; surface their type plus that type's description.
            if (const std::string* vt = index->LookupVariableType(word); vt && !vt->empty())
            {
                std::string displayType = *vt;
                if (const VariableInfo* vi = index->LookupVariable(word);
                    vi != nullptr && !vi->displayTypeName.empty())
                    displayType = vi->displayTypeName;
                value = CodeFence(displayType + " " + word);
                AppendTypeDoc(value, displayType, index.get());
            }
            else
            {
                // Bare member reference via implicit 'this' inside a method.
                def = ResolveImplicitThisMember(index.get(), text, line, character, word);
            }
        }
        if (def)
        {
            std::vector<std::string> cands;
            cands.push_back(def->signatureMarkdown);
            for (const auto& s : def->overloadSignatures)
                cands.push_back(s);

            // For an overloaded call, narrow to the single overload whose parameter
            // count matches the call's argument count. Only narrow on an unambiguous
            // single match - otherwise show the full set so the real target is never
            // hidden (default parameters and varargs are not reflected in the count).
            bool narrowed = false;
            if (def->kind == SymbolKind::Function && cands.size() > 1)
            {
                int argc = CountCallArgsAtCursor(text, line, character);
                if (argc >= 0)
                {
                    std::vector<std::string> matched;
                    for (const auto& c : cands)
                        if (SigParamCount(c) == argc) matched.push_back(c);
                    if (matched.size() == 1) { cands = std::move(matched); narrowed = true; }
                }
            }

            std::string sig;
            for (size_t i = 0; i < cands.size(); ++i) { if (i) sig += "\n"; sig += cands[i]; }
            value = CodeFence(sig);
            // The overload set carries no per-overload doc, so only show the doc when
            // not narrowed to a non-primary overload.
            if (!def->docComment.empty() && (!narrowed || cands[0] == def->signatureMarkdown))
                value += "\n\n" + def->docComment;
            // For a field, also show the description of the field's own type.
            if (def->kind == SymbolKind::Field)
                AppendTypeDoc(value, def->signatureMarkdown, index.get());
        }

        if (value.empty()) { SendResponse(id, nullptr); return; }

        SendResponse(id, {
            {"contents", {
                {"kind", "markdown"},
                {"value", value}
            }}
        });
    }

    // For a generic instantiation mangled as "array$Explosion", returns "array".
    // Returns the name unchanged if no "$" separator is present.
    static std::string StripGenericSuffix(const std::string& name)
    {
        return std::string(MangledBase(name));
    }

    // Leading type-name path of a decorated type or a "Type name" signature, e.g.
    // "Context* ctx" -> "Context", "list<int> xs" -> "list", "os.ns.T v" -> "os.ns.T".
    // Skips any leading "[annotation] " groups that field signatures may carry.
    static std::string BaseTypeName(const std::string& s)
    {
        size_t i = 0;
        for (;;)
        {
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            if (i < s.size() && s[i] == '[')
            {
                size_t close = s.find(']', i);
                if (close == std::string::npos) break;
                i = close + 1;
                continue;
            }
            break;
        }
        size_t start = i;
        while (i < s.size() && (std::isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '.' || s[i] == ':'))
            ++i;
        return s.substr(start, i - start);
    }

    // Strip trailing pointer stars / spaces from a type name ("Foo*" -> "Foo").
    static std::string StripPointer(std::string t)
    {
        while (!t.empty() && (t.back() == '*' || t.back() == ' '))
            t.pop_back();
        return t;
    }

    // Resolve the spelling recorded for a receiver to the index's member key.
    static std::string ResolveMemberTypeName(LspSymbolIndex* index, const std::string& type)
    {
        std::string base = StripPointer(type);
        for (int hops = 0; hops < 16; ++hops)
        {
            if (base == "string")
            {
                // The builtin string keeps its friendly spelling, while its generic
                // member instantiation is indexed as list$string.
                if (index->Lookup("list$string")
                    || !index->LookupPrefix("list$string.").empty())
                    base = "list$string";
                break;
            }

            const SymbolDef* alias = index->Lookup(base);
            if (alias == nullptr || alias->kind != SymbolKind::TypeAlias)
                break;
            size_t equal = alias->signatureMarkdown.find('=');
            if (equal == std::string::npos) break;
            std::string target = BaseTypeName(alias->signatureMarkdown.substr(equal + 1));
            if (target.empty() || target == base) break;
            base = StripPointer(target);
        }
        return base;
    }

    // Element type of an indexed container/array/pointer type:
    //   "array$Sphere" -> "Sphere", "Sphere[10]"/"Sphere[]" -> "Sphere",
    //   "Sphere*" -> "Sphere". A fixed array stores its element type directly, so a
    // plain "Sphere" (no container wrapper) is returned unchanged.
    static std::string ElementType(const std::string& type)
    {
        std::string t = type;
        if (size_t br = t.find('['); br != std::string::npos)
            t = t.substr(0, br);
        while (!t.empty() && t.back() == ' ') t.pop_back();
        if (!t.empty() && t.back() == '*') return StripPointer(t);
        if (std::string_view base = MangledBase(t); base != t && !base.empty())
            return t.substr(base.size() + 1);
        return t;
    }

    // Split a receiver segment into its base name and the number of "[...]" subscript
    // groups, e.g. "g_spheres[0]" -> {"g_spheres", 1}, "m[a][b]" -> {"m", 2}.
    static std::pair<std::string, int> SplitSubscript(const std::string& seg)
    {
        size_t b = seg.find('[');
        if (b == std::string::npos) return {seg, 0};
        int groups = 0;
        for (char c : seg) if (c == '[') ++groups;
        return {seg.substr(0, b), groups};
    }

    // Split a receiver chain into segments across "." and "->" separators, e.g.
    // "wctx->qNormal" -> {"wctx","qNormal"}, "os.windows" -> {"os","windows"}.
    static std::vector<std::string> SplitReceiverChain(const std::string& r)
    {
        std::vector<std::string> segs;
        std::string cur;
        for (size_t i = 0; i < r.size(); )
        {
            if (r[i] == '.') { if (!cur.empty()) { segs.push_back(cur); cur.clear(); } ++i; }
            else if (r[i] == '-' && i + 1 < r.size() && r[i + 1] == '>')
            { if (!cur.empty()) { segs.push_back(cur); cur.clear(); } i += 2; }
            else { cur.push_back(r[i]); ++i; }
        }
        if (!cur.empty()) segs.push_back(cur);
        return segs;
    }

    // Look up "Type.member", tolerating a pointer/qualified/generic-mangled type.
    static const SymbolDef* LookupMember(LspSymbolIndex* index, const std::string& type, const std::string& member)
    {
        std::string base = ResolveMemberTypeName(index, type);
        if (const SymbolDef* d = index->Lookup(base + "." + member)) return d;
        size_t dot = base.rfind('.');
        if (dot != std::string::npos)
            if (const SymbolDef* d = index->Lookup(base.substr(dot + 1) + "." + member)) return d;
        return index->Lookup(StripGenericSuffix(base) + "." + member);
    }

    // Resolve the symbol a cursor word refers to, honoring a "receiver."/"receiver->"
    // qualifier (including chains like "wctx->qNormal->member") so field/method
    // accesses resolve to "Type.member". receiverOut reports the qualifier text
    // (empty if the word was a bare identifier).
    const SymbolDef* ResolveQualifiedSymbol(LspSymbolIndex* index, const std::string& text,
                                            int line, int character, const std::string& word,
                                            std::string& receiverOut)
    {
        receiverOut.clear();
        if (word.empty()) return nullptr;
        receiverOut = extractReceiverAt(text, line, character).first;
        if (receiverOut.empty())
            return index->Lookup(word);

        std::vector<std::string> segs = SplitReceiverChain(receiverOut);
        if (segs.empty())
            return index->Lookup(word);

        // Member chain: resolve the head segment's type. It is either a local/param
        // variable, or a field of the enclosing type reached via implicit 'this'
        // (e.g. '_lock.sleep_cv()' where _lock is a class field). A "[...]" subscript
        // on a segment (e.g. 'g_spheres[0].center') steps to the element type. Then
        // walk each intermediate field to its type and resolve the final word on it.
        auto [head, headSubs] = SplitSubscript(segs[0]);
        std::string curType;
        if (const std::string* vt = index->LookupVariableType(head))
        {
            curType = *vt;
        }
        else
        {
            std::string encl = findEnclosingTypeName(text, line, character);
            if (!encl.empty())
                if (const SymbolDef* h = LookupMember(index, encl, head))
                    curType = BaseTypeName(h->signatureMarkdown);
        }
        if (!curType.empty())
        {
            for (int k = 0; k < headSubs; ++k) curType = ElementType(curType);
            for (size_t i = 1; i < segs.size(); ++i)
            {
                auto [seg, subs] = SplitSubscript(segs[i]);
                const SymbolDef* f = LookupMember(index, curType, seg);
                if (!f) return nullptr;
                curType = BaseTypeName(f->signatureMarkdown);
                if (curType.empty()) return nullptr;
                for (int k = 0; k < subs; ++k) curType = ElementType(curType);
            }
            return LookupMember(index, curType, word);
        }

        // Namespace or type path (no variable head): "Math.square", "os.windows._SystemInfo".
        std::string joined;
        for (size_t i = 0; i < segs.size(); ++i) { if (i) joined += '.'; joined += segs[i]; }
        return LookupEnclosingNamespaceMember(index,
            findEnclosingNamespaceName(text, line, character), joined + "." + word);
    }

    // Resolve a bare word as a member accessed via implicit 'this' inside a method,
    // by resolving it against the struct/class whose body encloses the cursor.
    // True when a local or parameter of this file's enclosing function is named `word` at `line`.
    // A same-named variable of another file is no local: the index's name fallback returns those.
    bool LocalInScope(LspSymbolIndex* index, const std::string& filePath, int line, const std::string& word)
    {
        int scopeStartLine = 0;
        int scopeEndLine = 0;
        auto functions = index->FunctionsEnclosing(filePath, line + 1);
        if (!functions.empty())
        {
            const FunctionRange* closest = *std::min_element(functions.begin(), functions.end(),
                [](const FunctionRange* a, const FunctionRange* b) {
                    return (a->endLine - a->startLine) < (b->endLine - b->startLine);
                });
            scopeStartLine = closest->startLine;
            scopeEndLine = closest->endLine;
        }
        const VariableInfo* vi = index->LookupVariable(word, filePath, line + 1, scopeStartLine, scopeEndLine);
        return vi != nullptr && vi->file == filePath;
    }

    const SymbolDef* ResolveImplicitThisMember(LspSymbolIndex* index, const std::string& text,
                                               int line, int character, const std::string& word)
    {
        if (word.empty()) return nullptr;
        std::string encl = findEnclosingTypeName(text, line, character);
        if (encl.empty()) return nullptr;
        return LookupMember(index, encl, word);
    }

    // True if the word at the cursor is the name being declared (preceded by a type),
    // e.g. the 'inner' in "InnerStruct inner;". Such a site is itself a definition, so
    // go-to-definition should not resolve it as a member use.
    bool isDeclarationContext(const std::string& text, int line, int character, LspSymbolIndex* index)
    {
        std::string lineText = getLineText(text, line);
        size_t col = static_cast<size_t>(character) < lineText.size() ? (size_t)character : lineText.size();
        size_t ws = col;
        while (ws > 0 && isWordChar(lineText[ws - 1])) --ws;
        size_t e = ws;
        while (e > 0 && (lineText[e - 1] == ' ' || lineText[e - 1] == '\t')) --e;
        size_t p = e;
        while (p > 0 && isWordChar(lineText[p - 1])) --p;
        if (p == e) return false;
        std::string prev = lineText.substr(p, e - p);
        static const char* const prims[] = {
            "void", "char", "short", "int", "long", "ulong", "float", "double", "bool", "_Bool", "string",
            "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128", "c8", "c16", "c32", "wchar", "signed", "unsigned"
        };
        for (const char* t : prims)
            if (prev == t) return true;
        const SymbolDef* d = index->Lookup(prev);
        return d && (d->kind == SymbolKind::Struct || d->kind == SymbolKind::Interface
                     || d->kind == SymbolKind::TypeAlias);
    }

    // Append a struct/interface type's own description to a field/variable hover so
    // hovering "ctx" also shows what its type is. No-op for primitives (no symbol).
    void AppendTypeDoc(std::string& value, const std::string& typeSig, LspSymbolIndex* index)
    {
        std::string base = BaseTypeName(typeSig);
        if (base.empty()) return;
        const SymbolDef* td = index->Lookup(base);
        if (!td) td = index->Lookup(StripGenericSuffix(base));
        if (!td || (td->kind != SymbolKind::Struct && td->kind != SymbolKind::Interface))
            return;
        value += "\n\n---\n\n" + CodeFence(td->signatureMarkdown);
        if (!td->docComment.empty())
            value += "\n\n" + td->docComment;
    }

    void HandleDefinition(const nlohmann::json& msg, const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        if (!params) { SendResponse(id, nullptr); return; }

        std::string uri;
        int line = 0, character = 0;
        ExtractTextDocPosition(*params, uri, line, character);

        std::string text;
        std::string filePath;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
            {
                text     = it->second.text;
                filePath = it->second.filePath;
            }
        }

        // Import line: jump directly to the imported file.
        std::string importFile = extractImportFilename(text, line);
        if (!importFile.empty())
        {
            std::string resolved = resolveImportPath(filePath, importFile, importSearchDirs_, runtimeDir_);
            if (!resolved.empty())
            {
                lsp::Range range{ {0, 0}, {0, 0} };
                SendResponse(id, nlohmann::json::array({ lsp::locationToJson(lsp::Location{ filePathToUri(resolved), range }) }));
                return;
            }
        }

        std::string word = extractWordAt(text, line, character);
        auto index = GetCurrentIndex();

        // Resolve via "receiver."/"receiver->" qualifier when present, else a plain
        // lookup. An unqualified Lookup(word) on a method name like "get" could
        // otherwise hijack the answer with a same-named top-level function.
        std::string receiver;
        const SymbolDef* def = index->LookupResolvedCall(filePath, line + 1, character, word);
        // A bare member (static or field) of the enclosing struct wins over a global of the same name.
        if (!def && extractReceiverAt(text, line, character).first.empty() && !word.empty()
            && !LocalInScope(index.get(), filePath, line, word)
            && !isDeclarationContext(text, line, character, index.get()))
            def = ResolveImplicitThisMember(index.get(), text, line, character, word);
        if (!def)
            def = ResolveQualifiedSymbol(index.get(), text, line, character, word, receiver);

        // Cursor is on a variable name. Prefer jumping to the variable's own
        // declaration site when we recorded one; otherwise fall through to
        // the type's definition (legacy behavior for unlocated entries).
        if (!def && receiver.empty() && !word.empty())
        {
            int scopeStartLine = 0;
            int scopeEndLine = 0;
            auto functions = index->FunctionsEnclosing(filePath, line + 1);
            if (!functions.empty())
            {
                const FunctionRange* closest = *std::min_element(functions.begin(), functions.end(),
                    [](const FunctionRange* a, const FunctionRange* b) {
                        return (a->endLine - a->startLine) < (b->endLine - b->startLine);
                    });
                scopeStartLine = closest->startLine;
                scopeEndLine = closest->endLine;
            }
            if (const VariableInfo* vi = index->LookupVariable(word, filePath, line + 1,
                                                                scopeStartLine, scopeEndLine))
            {
                if (vi->line > 0 && !vi->file.empty())
                {
                    lsp::Range range{
                        { vi->line - 1, vi->column },
                        { vi->line - 1, vi->column + (int)word.size() }
                    };
                    lsp::Location loc{ filePathToUri(vi->file), range };
                    SendResponse(id, nlohmann::json::array({ lsp::locationToJson(loc) }));
                    return;
                }
                if (!vi->typeName.empty())
                {
                    def = index->Lookup(vi->typeName);
                    if (!def)
                    {
                        size_t dot = vi->typeName.rfind('.');
                        if (dot != std::string::npos)
                            def = index->Lookup(vi->typeName.substr(dot + 1));
                    }
                }
            }
        }

        // Bare member reference via implicit 'this' inside a method. Skip declaration
        // sites ("Type name;") - the cursor is already at a definition there.
        if (!def && receiver.empty() && !word.empty()
            && !isDeclarationContext(text, line, character, index.get()))
            def = ResolveImplicitThisMember(index.get(), text, line, character, word);
        if (!def) { SendResponse(id, nullptr); return; }

        lsp::Range range{
            { def->line - 1, def->column },
            { def->line - 1, def->column + (int)def->name.size() }
        };
        lsp::Location loc{ filePathToUri(def->file), range };
        SendResponse(id, nlohmann::json::array({ lsp::locationToJson(loc) }));
    }

    void HandleCompletion(const nlohmann::json& msg, const std::optional<nlohmann::json>& id)
    {
        int line = 0, character = 0;
        std::string uri, text;
        if (const auto* params = GetParams(msg))
            ExtractTextDocPosition(*params, uri, line, character);
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
                text = it->second.text;
        }

        auto index = GetCurrentIndex();
        nlohmann::json items = nlohmann::json::array();

        auto [receiver, partial] = extractReceiverAt(text, line, character);
        if (!receiver.empty())
        {
            // Resolve variable name to its type; fall back to treating receiver as type/namespace name.
            std::string typeName = receiver;
            if (auto* vt = index->LookupVariableType(receiver))
                typeName = *vt;
            typeName = ResolveMemberTypeName(index.get(), typeName);

            // LookupPrefix("TypeName.partial") returns matching fields and methods.
            auto members = index->LookupPrefix(typeName + "." + partial);
            // Generic instantiation: also try the template name (e.g. "array" from
            // "array$Explosion") so methods defined on the template show up.
            if (members.empty())
                members = index->LookupPrefix(StripGenericSuffix(typeName) + "." + partial);
            for (const SymbolDef* def : members)
            {
                // Strip the qualifying type prefix ("X.method" -> "method") regardless
                // of whether the prefix is the variable's actual type or its template.
                size_t dot = def->name.rfind('.');
                std::string label = dot != std::string::npos
                    ? def->name.substr(dot + 1)
                    : def->name;
                nlohmann::json item = {{"label", label}, {"detail", def->signatureMarkdown}};
                switch (def->kind)
                {
                    case SymbolKind::Function: item["kind"] = lsp::CompletionItemKindFunction; break;
                    case SymbolKind::Field:    item["kind"] = lsp::CompletionItemKindField;    break;
                    default: break;
                }
                items.push_back(std::move(item));
            }
        }
        else
        {
            // Global prefix completion.
            std::string prefix = extractWordAt(text, line, character);
            auto defs = index->LookupPrefix(prefix);
            for (const SymbolDef* def : defs)
            {
                nlohmann::json item = {
                    {"label",  def->displayName.empty() ? def->name : def->displayName},
                    {"detail", def->signatureMarkdown}
                };
                switch (def->kind)
                {
                    case SymbolKind::Function:  item["kind"] = lsp::CompletionItemKindFunction;  break;
                    case SymbolKind::Struct:    item["kind"] = lsp::CompletionItemKindStruct;    break;
                    case SymbolKind::Interface: item["kind"] = lsp::CompletionItemKindInterface; break;
                    case SymbolKind::Namespace: item["kind"] = lsp::CompletionItemKindModule;    break;
                    case SymbolKind::TypeAlias: item["kind"] = lsp::CompletionItemKindTypeParam; break;
                    case SymbolKind::Field:     item["kind"] = lsp::CompletionItemKindField;     break;
                    case SymbolKind::Variable:  item["kind"] = lsp::CompletionItemKindVariable;  break;
                }
                items.push_back(std::move(item));
            }
        }
        SendResponse(id, { {"isIncomplete", false}, {"items", std::move(items)} });
    }

    static int LspSymbolKindValue(SymbolKind kind)
    {
        switch (kind)
        {
            case SymbolKind::Function:  return 12;
            case SymbolKind::Struct:    return 23;
            case SymbolKind::Interface: return 11;
            case SymbolKind::Namespace: return 3;
            case SymbolKind::TypeAlias: return 26;
            case SymbolKind::Field:     return 8;
            case SymbolKind::Variable:  return 13;
        }
        return 13;
    }

    static std::string DisplaySymbolName(const SymbolDef& def)
    {
        return def.displayName.empty() ? def.name : def.displayName;
    }

    static nlohmann::json SymbolRange(const SymbolDef& def)
    {
        const std::string name = DisplaySymbolName(def);
        lsp::Position start{std::max(0, def.line - 1), std::max(0, def.column)};
        lsp::Position end{start.line, start.character + static_cast<int>(name.size())};
        return lsp::rangeToJson({start, end});
    }

    void HandleSignatureHelp(const nlohmann::json& msg,
                             const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        if (!params) { SendResponse(id, nullptr); return; }

        std::string uri;
        int line = 0, character = 0;
        ExtractTextDocPosition(*params, uri, line, character);
        std::string text;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
                text = it->second.text;
        }

        std::string word = extractWordAt(text, line, character);
        auto index = GetCurrentIndex();
        std::string receiver;
        const SymbolDef* def = ResolveQualifiedSymbol(index.get(), text, line, character,
                                                      word, receiver);
        if (!def && !word.empty() && receiver.empty())
            def = index->Lookup(word);
        if (!def || def->kind != SymbolKind::Function)
        {
            SendResponse(id, nullptr);
            return;
        }

        std::vector<std::string> signatures;
        signatures.push_back(def->signatureMarkdown);
        signatures.insert(signatures.end(), def->overloadSignatures.begin(),
                          def->overloadSignatures.end());
        nlohmann::json result = {
            {"signatures", nlohmann::json::array()},
            {"activeSignature", 0},
            {"activeParameter", 0}
        };
        for (const std::string& signature : signatures)
        {
            nlohmann::json item = {{"label", signature}};
            if (!def->docComment.empty())
                item["documentation"] = def->docComment;
            result["signatures"].push_back(std::move(item));
        }
        SendResponse(id, std::move(result));
    }

    void HandleDocumentSymbol(const nlohmann::json& msg,
                              const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        if (!params) { SendResponse(id, nlohmann::json::array()); return; }
        std::string uri = params->contains("textDocument") && (*params)["textDocument"].is_object()
            ? (*params)["textDocument"].value("uri", "") : std::string{};
        const std::string file = uriToFilePath(uri);
        auto index = GetCurrentIndex();
        nlohmann::json result = nlohmann::json::array();
        for (const auto& [name, def] : index->Symbols())
        {
            if (!file.empty() && def.file != file)
                continue;
            const std::string displayName = DisplaySymbolName(def);
            nlohmann::json item = {
                {"name", displayName},
                {"detail", def.signatureMarkdown},
                {"kind", LspSymbolKindValue(def.kind)},
                {"range", SymbolRange(def)},
                {"selectionRange", SymbolRange(def)}
            };
            result.push_back(std::move(item));
        }
        SendResponse(id, std::move(result));
    }

    void HandleWorkspaceSymbol(const nlohmann::json& msg,
                               const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        const std::string query = params ? params->value("query", "") : std::string{};
        auto index = GetCurrentIndex();
        nlohmann::json result = nlohmann::json::array();
        for (const auto& [name, def] : index->Symbols())
        {
            const std::string displayName = DisplaySymbolName(def);
            if (!query.empty() && displayName.find(query) == std::string::npos
                && name.find(query) == std::string::npos)
                continue;
            result.push_back({
                {"name", displayName},
                {"detail", def.signatureMarkdown},
                {"kind", LspSymbolKindValue(def.kind)},
                {"location", {
                    {"uri", filePathToUri(def.file)},
                    {"range", SymbolRange(def)}
                }}
            });
        }
        SendResponse(id, std::move(result));
    }

    void HandleRunDiagnostics(const nlohmann::json& msg)
    {
        const auto* params = GetParams(msg);
        if (!params) return;

        std::string uri      = params->value("uri", "");
        std::string filePath = uriToFilePath(uri);
        std::string text;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            if (auto it = docs_.find(uri); it != docs_.end())
                text = it->second.text;
        }
        if (!filePath.empty())
            EnqueueAnalysis(uri, filePath, text);
    }

    void HandleViewAssembly(const nlohmann::json& msg, const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        if (!id || !params || !params->contains("uri") || !(*params)["uri"].is_string()
            || !params->contains("kind") || !(*params)["kind"].is_string()
            || ((*params)["kind"] != "ir" && (*params)["kind"] != "asm"))
        {
            SendError(id, -32602, "Invalid cflat/viewAssembly parameters");
            return;
        }

        const std::string uri = (*params)["uri"].get<std::string>();
        {
            std::lock_guard<std::mutex> lock(viewUrisMutex_);
            viewUris_.insert(uri);
        }
        const std::string kind = (*params)["kind"].get<std::string>();
        int optLevel = 0;
        if (params->contains("optimized"))
        {
            if (!(*params)["optimized"].is_boolean())
            {
                SendError(id, -32602, "Invalid cflat/viewAssembly optimized parameter");
                return;
            }
            if ((*params)["optimized"].get<bool>())
                optLevel = 2;
        }
        if (params->contains("optLevel"))
        {
            const auto& value = (*params)["optLevel"];
            if (!value.is_number_integer())
            {
                SendError(id, -32602, "Invalid cflat/viewAssembly optLevel parameter");
                return;
            }
            auto rawLevel = value.get<int64_t>();
            if (rawLevel < 0 || rawLevel > 2)
            {
                SendError(id, -32602, "Invalid cflat/viewAssembly optLevel parameter");
                return;
            }
            optLevel = static_cast<int>(rawLevel);
        }

        bool wholeModule = false;
        if (params->contains("wholeModule"))
        {
            if (!(*params)["wholeModule"].is_boolean())
            {
                SendError(id, -32602, "Invalid cflat/viewAssembly wholeModule parameter");
                return;
            }
            wholeModule = (*params)["wholeModule"].get<bool>();
        }

        std::optional<std::string> function;
        std::optional<int> line;
        if (params->contains("filter"))
        {
            const auto& filter = (*params)["filter"];
            if (!filter.is_object())
            {
                SendError(id, -32602, "Invalid cflat/viewAssembly filter");
                return;
            }
            if (filter.contains("function"))
            {
                if (!filter["function"].is_string())
                {
                    SendError(id, -32602, "Invalid cflat/viewAssembly function filter");
                    return;
                }
                function = filter["function"].get<std::string>();
                if (function->empty())
                {
                    SendError(id, -32602, "Invalid cflat/viewAssembly function filter");
                    return;
                }
            }
            if (filter.contains("line"))
            {
                if (!filter["line"].is_number_integer())
                {
                    SendError(id, -32602, "Invalid cflat/viewAssembly line filter");
                    return;
                }
                auto rawLine = filter["line"].get<int64_t>();
                if (rawLine <= 0 || rawLine > (std::numeric_limits<int>::max)())
                {
                    SendError(id, -32602, "Invalid cflat/viewAssembly line filter");
                    return;
                }
                line = static_cast<int>(rawLine);
            }
        }

        OpenDocument doc;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            auto it = docs_.find(uri);
            if (it == docs_.end())
            {
                SendError(id, -32602, "Unknown document URI");
                return;
            }
            doc = it->second;
        }
        IrRequest request{*id, kind, optLevel, function, line, wholeModule};
        if (TrySendCachedView(uri, doc.text, request))
            return;
        EnqueueAnalysis(uri, doc.filePath, doc.text, std::move(request));
    }

    // Rides the IrRequest path deliberately: every "a response is owed" guard and the
    // generation-skip bypass key on irRequest being present.
    void HandleOptimizationInfo(const nlohmann::json& msg, const std::optional<nlohmann::json>& id)
    {
        const auto* params = GetParams(msg);
        if (!id || !params || !params->contains("uri") || !(*params)["uri"].is_string())
        {
            SendError(id, -32602, "Invalid cflat/optimizationInfo parameters");
            return;
        }

        const std::string uri = (*params)["uri"].get<std::string>();
        {
            std::lock_guard<std::mutex> lock(viewUrisMutex_);
            viewUris_.insert(uri);
        }
        int optLevel = 2;
        if (params->contains("optLevel"))
        {
            const auto& value = (*params)["optLevel"];
            if (!value.is_number_integer())
            {
                SendError(id, -32602, "Invalid cflat/optimizationInfo optLevel parameter");
                return;
            }
            auto rawLevel = value.get<int64_t>();
            if (rawLevel < 0 || rawLevel > 2)
            {
                SendError(id, -32602, "Invalid cflat/optimizationInfo optLevel parameter");
                return;
            }
            optLevel = static_cast<int>(rawLevel);
        }

        // Remarks make the pipeline build a diagnostic for every decision it reports, so
        // a client that only wants the counters can opt out.
        bool withRemarks = true;
        if (params->contains("remarks"))
        {
            if (!(*params)["remarks"].is_boolean())
            {
                SendError(id, -32602, "Invalid cflat/optimizationInfo remarks parameter");
                return;
            }
            withRemarks = (*params)["remarks"].get<bool>();
        }

        OpenDocument doc;
        {
            std::lock_guard<std::mutex> lock(docsMutex_);
            auto it = docs_.find(uri);
            if (it == docs_.end())
            {
                SendError(id, -32602, "Unknown document URI");
                return;
            }
            doc = it->second;
        }
        IrRequest request{*id, "optinfo", optLevel, std::nullopt, std::nullopt};
        request.withRemarks = withRemarks;
        if (TrySendCachedView(uri, doc.text, request))
            return;
        EnqueueAnalysis(uri, doc.filePath, doc.text, std::move(request));
    }

    // -----------------------------------------------------------------------
    // Job dispatch - every analysis goes through the worker pool.
    // -----------------------------------------------------------------------

    struct AnalysisJob
    {
        std::string uri;
        std::string filePath;
        std::string text;
        uint64_t    textHash = 0;
        uint64_t    generation = 0;
        bool        analyzeDebugInfo = false;
        struct IrRequest
        {
            nlohmann::json id;
            std::string kind;
            int optLevel = 0;
            std::optional<std::string> function;
            std::optional<int> line;
            bool wholeModule = false;
            bool withRemarks = true;   // optinfo only
        };
        std::optional<IrRequest> irRequest;
    };

    struct InFlightAnalysisKey
    {
        std::string uri;
        uint64_t textHash = 0;
        uint64_t textLen = 0;

        bool operator==(const InFlightAnalysisKey& other) const
        {
            return uri == other.uri && textHash == other.textHash && textLen == other.textLen;
        }
    };

    struct InFlightAnalysisKeyHash
    {
        size_t operator()(const InFlightAnalysisKey& key) const
        {
            size_t result = std::hash<std::string>{}(key.uri);
            result ^= std::hash<uint64_t>{}(key.textHash) + 0x9e3779b9u + (result << 6) + (result >> 2);
            result ^= std::hash<uint64_t>{}(key.textLen) + 0x9e3779b9u + (result << 6) + (result >> 2);
            return result;
        }
    };

    using IrRequest = AnalysisJob::IrRequest;

    struct ViewCacheKey
    {
        std::string uri;
        uint64_t textHash = 0;
        uint64_t textLen = 0;
        std::string kind;
        int optLevel = 0;
        std::optional<std::string> function;
        std::optional<int> line;
        bool wholeModule = false;
        bool withRemarks = true;

        bool operator==(const ViewCacheKey& other) const
        {
            return uri == other.uri && textHash == other.textHash && textLen == other.textLen
                && kind == other.kind && optLevel == other.optLevel
                && function == other.function && line == other.line
                && wholeModule == other.wholeModule
                && withRemarks == other.withRemarks;
        }
    };

    struct ViewCacheEntry
    {
        ViewCacheKey key;
        nlohmann::json result;
    };

    static constexpr size_t kViewCacheCapacity = 8;

    struct AnalysisRecord
    {
        std::string uri;
        uint64_t textHash = 0;
        uint64_t textLen = 0;
        bool analyzeDebugInfo = false;
        bool ok = false;
        std::shared_ptr<LspSymbolIndex> index;
    };

    static uint64_t TextHash(const std::string& text)
    {
        return static_cast<uint64_t>(std::hash<std::string>{}(text));
    }

    ViewCacheKey MakeViewCacheKey(const std::string& uri, const std::string& text,
                                  const IrRequest& request) const
    {
        return {
            uri, TextHash(text), static_cast<uint64_t>(text.size()), request.kind,
            request.optLevel, request.function, request.line, request.wholeModule,
            request.withRemarks
        };
    }

    void EnqueueAnalysis(const std::string& uri, const std::string& filePath, const std::string& text,
                         std::optional<IrRequest> irRequest = std::nullopt)
    {
        AnalysisJob job;
        job.uri = uri;
        job.filePath = filePath;
        job.text = text;
        job.textHash = TextHash(text);
        job.irRequest = std::move(irRequest);
        job.analyzeDebugInfo = job.irRequest.has_value();
        if (!job.analyzeDebugInfo)
        {
            std::lock_guard<std::mutex> lock(viewUrisMutex_);
            job.analyzeDebugInfo = viewUris_.contains(uri);
        }
        {
            std::lock_guard<std::mutex> lock(uriGenMutex_);
            job.generation = ++uriGeneration_[uri];
        }
        {
            std::lock_guard<std::mutex> lock(jobMutex_);
            jobQueue_.push_back(std::move(job));
        }
        jobCV_.notify_one();
    }

    std::optional<nlohmann::json> TouchCachedView(const ViewCacheKey& key)
    {
        std::lock_guard<std::mutex> lock(viewCacheMutex_);
        for (auto it = viewCache_.begin(); it != viewCache_.end(); ++it)
        {
            if (!(it->key == key))
                continue;
            auto entry = std::move(*it);
            viewCache_.erase(it);
            viewCache_.push_front(std::move(entry));
            return viewCache_.front().result;
        }
        return std::nullopt;
    }

    void InsertCachedView(const ViewCacheKey& key, nlohmann::json result)
    {
        std::lock_guard<std::mutex> lock(viewCacheMutex_);
        for (auto it = viewCache_.begin(); it != viewCache_.end();)
        {
            if (it->key == key)
                it = viewCache_.erase(it);
            else
                ++it;
        }
        viewCache_.push_front({key, std::move(result)});
        if (viewCache_.size() > kViewCacheCapacity)
            viewCache_.pop_back();
    }

    static void SetResponseTimings(nlohmann::json& result, ViewTimings& timings)
    {
        timings.incremental = result.value("timings", nlohmann::json::object())
                              .value("incremental", false);
        result["timings"] = {
            {"analyzeMs", timings.analyzeMs},
            {"emitMs", timings.emitMs},
            {"totalMs", timings.totalMs},
            {"incremental", timings.incremental}
        };
    }

    bool TrySendCachedView(const std::string& uri, const std::string& text,
                           const IrRequest& request)
    {
        auto cached = TouchCachedView(MakeViewCacheKey(uri, text, request));
        if (!cached)
            return false;

        AnalysisJob job;
        job.uri = uri;
        job.text = text;
        job.textHash = TextHash(text);
        job.irRequest = request;
        ViewTimings timings;
        SetResponseTimings(*cached, timings);
        (*cached)["cached"] = true;
        if (request.kind == "optinfo")
        {
            size_t functions = (*cached).value("functions", nlohmann::json::array()).size();
            size_t remarks = (*cached).value("remarks", nlohmann::json::array()).size();
            LogViewTiming(job, timings, 0, 0, functions, remarks, true);
        }
        else
        {
            size_t textSize = (*cached).value("text", std::string{}).size();
            size_t mappings = (*cached).value("mappings", nlohmann::json::array()).size();
            LogViewTiming(job, timings, textSize, mappings, 0, 0, true);
        }
        SendResponse(std::optional<nlohmann::json>{request.id}, std::move(*cached));
        return true;
    }

    bool AnalysisRecordMatches(size_t slot, const AnalysisJob& job) const
    {
        if (!job.irRequest)
            return false;
        std::lock_guard<std::mutex> lock(analysisRecordMutex_);
        const auto& record = analysisRecords_[slot];
        return record.ok && record.analyzeDebugInfo
            && record.uri == job.uri
            && record.textHash == job.textHash
            && record.textLen == static_cast<uint64_t>(job.text.size())
            && record.index != nullptr;
    }

    bool AnalysisRecordUriMatches(size_t slot, const AnalysisJob& job) const
    {
        if (!job.irRequest)
            return false;
        std::lock_guard<std::mutex> lock(analysisRecordMutex_);
        const auto& record = analysisRecords_[slot];
        return record.ok && record.analyzeDebugInfo && record.uri == job.uri;
    }

    bool AnalysisInFlight(const AnalysisJob& job) const
    {
        if (!job.analyzeDebugInfo)
            return false;
        const InFlightAnalysisKey key{
            job.uri, job.textHash, static_cast<uint64_t>(job.text.size())
        };
        return inFlightAnalyses_.find(key) != inFlightAnalyses_.end();
    }

    void PublishAnalysisInFlight(const AnalysisJob& job, size_t slot)
    {
        if (!job.analyzeDebugInfo)
            return;
        const InFlightAnalysisKey key{
            job.uri, job.textHash, static_cast<uint64_t>(job.text.size())
        };
        inFlightAnalyses_.emplace(key, slot);
    }

    void RemoveAnalysisInFlight(const AnalysisJob& job, size_t slot)
    {
        if (!job.analyzeDebugInfo)
            return;
        const InFlightAnalysisKey key{
            job.uri, job.textHash, static_cast<uint64_t>(job.text.size())
        };
        auto range = inFlightAnalyses_.equal_range(key);
        for (auto it = range.first; it != range.second; ++it)
        {
            if (it->second == slot)
            {
                inFlightAnalyses_.erase(it);
                return;
            }
        }
    }

    std::shared_ptr<LspSymbolIndex> ReusableAnalysisIndex(size_t slot, const AnalysisJob& job) const
    {
        if (!job.irRequest)
            return nullptr;
        std::lock_guard<std::mutex> lock(analysisRecordMutex_);
        const auto& record = analysisRecords_[slot];
        if (!record.ok || !record.analyzeDebugInfo || record.uri != job.uri
            || record.textHash != job.textHash
            || record.textLen != static_cast<uint64_t>(job.text.size())
            || !record.index)
            return nullptr;
        return record.index;
    }

    void ClearAnalysisRecord(size_t slot)
    {
        std::lock_guard<std::mutex> lock(analysisRecordMutex_);
        analysisRecords_[slot] = {};
    }

    void SetAnalysisRecord(size_t slot, const AnalysisJob& job,
                           const std::shared_ptr<LspSymbolIndex>& index)
    {
        std::lock_guard<std::mutex> lock(analysisRecordMutex_);
        analysisRecords_[slot] = {
            job.uri, job.textHash, static_cast<uint64_t>(job.text.size()),
            job.analyzeDebugInfo, true, index
        };
    }

    void ScheduleAnalysis(const std::string& uri, const std::string& filePath,
                          const std::string& text, bool immediate)
    {
        if (immediate)
        {
            EnqueueAnalysis(uri, filePath, text);
            return;
        }

        {
            std::unique_lock<std::mutex> lock(debounceMutex_);
            pendingUri_      = uri;
            pendingFilePath_ = filePath;
            pendingText_     = text;
            debounceGeneration_++;
            debounceCV_.notify_all();
        }

        if (!debounceThread_.joinable())
            debounceThread_ = std::thread([this] { DebounceWorker(); });
    }

    void DebounceWorker()
    {
        uint64_t lastFiredGen = 0;
        while (true)
        {
            uint64_t gen;
            std::string uri, filePath, text;
            {
                std::unique_lock<std::mutex> lock(debounceMutex_);
                // Wait until there's something new to debounce, or shutdown.
                debounceCV_.wait(lock, [&] {
                    return stopDebounce_ || debounceGeneration_ != lastFiredGen;
                });
                if (stopDebounce_) return;
                gen      = debounceGeneration_;
                uri      = pendingUri_;
                filePath = pendingFilePath_;
                text     = pendingText_;
            }

            // Wait the quiet period; if a new change arrives, restart the wait.
            {
                std::unique_lock<std::mutex> lock(debounceMutex_);
                debounceCV_.wait_for(lock, std::chrono::milliseconds(250),
                    [this, gen] { return stopDebounce_ || debounceGeneration_ != gen; });
                if (stopDebounce_) return;
                if (debounceGeneration_ != gen) continue;  // newer change, redo
            }

            lastFiredGen = gen;
            EnqueueAnalysis(uri, filePath, text);
        }
    }

    // -----------------------------------------------------------------------
    // Worker pool - each thread owns one backend slot.
    // -----------------------------------------------------------------------

    void WorkerLoop()
    {
        while (true)
        {
            AnalysisJob job;
            {
                std::unique_lock<std::mutex> lock(jobMutex_);
                jobCV_.wait(lock, [&] { return stopWorkers_ || !jobQueue_.empty(); });
                if (stopWorkers_) return;
                job = std::move(jobQueue_.front());
                jobQueue_.pop_front();
            }

            // Drop superseded jobs - a newer revision of this URI has been enqueued.
            {
                std::lock_guard<std::mutex> lock(uriGenMutex_);
                auto it = uriGeneration_.find(job.uri);
                if (!job.irRequest && it != uriGeneration_.end() && it->second != job.generation)
                    continue;
            }

            // Reserve a backend slot.
            size_t slot;
            {
                std::unique_lock<std::mutex> lock(backendMutex_);
                backendCV_.wait(lock, [&]
                {
                    if (freeBackends_.empty())
                        return false;
                    if (!job.irRequest)
                        return true;
                    for (size_t freeSlot : freeBackends_)
                        if (AnalysisRecordMatches(freeSlot, job))
                            return true;
                    return !AnalysisInFlight(job);
                });
                auto preferred = freeBackends_.end();
                if (job.irRequest)
                {
                    for (auto it = freeBackends_.begin(); it != freeBackends_.end(); ++it)
                    {
                        if (AnalysisRecordMatches(*it, job))
                        {
                            preferred = it;
                            break;
                        }
                    }
                    if (preferred == freeBackends_.end())
                        for (auto it = freeBackends_.begin(); it != freeBackends_.end(); ++it)
                            if (AnalysisRecordUriMatches(*it, job))
                            {
                                preferred = it;
                                break;
                            }
                }
                if (preferred != freeBackends_.end())
                {
                    slot = *preferred;
                    freeBackends_.erase(preferred);
                }
                else
                {
                    slot = freeBackends_.back();
                    freeBackends_.pop_back();
                }
                PublishAnalysisInFlight(job, slot);
            }

            // A single analysis must never take down the whole server: any C++ exception
            // that escapes here would call std::terminate on this worker thread. Catch it,
            // and always release the backend slot so the pool can't deadlock.
            bool responseSent = false;
            try
            {
                responseSent = RunAnalysisOnSlot(slot, job);
            }
            catch (const std::exception& e)
            {
                if (job.irRequest && !responseSent)
                    SendViewFailure(job, "analysis failed: " + std::string(e.what()));
                if (verbose_) std::cerr << std::format("[lsp] analysis threw on slot {}: {}\n", slot, e.what());
            }
            catch (...)
            {
                if (job.irRequest && !responseSent)
                    SendViewFailure(job, "analysis failed");
                if (verbose_) std::cerr << std::format("[lsp] analysis threw on slot {} (unknown)\n", slot);
            }

            {
                std::lock_guard<std::mutex> lock(backendMutex_);
                RemoveAnalysisInFlight(job, slot);
                freeBackends_.push_back(slot);
            }
            backendCV_.notify_all();
        }
    }

    bool RunAnalysisOnSlot(size_t slot, const AnalysisJob& job)
    {
        const auto requestStart = std::chrono::steady_clock::now();
        ViewTimings timings;
        auto finishTiming = [&]
        {
            timings.totalMs = ElapsedMs(requestStart);
        };
        const std::string& uri      = job.uri;
        const std::string& filePath = job.filePath;
        const std::string& text     = job.text;

        auto tracePath = BeginTimeTrace(job);
        LspTraceGuard traceGuard([this, tracePath](bool writeFile) { FinishTimeTrace(tracePath, writeFile); });

        LLVMBackend* backend = backendPool_[slot].get();
        std::shared_ptr<LspSymbolIndex> newIndex = ReusableAnalysisIndex(slot, job);
        const bool reuseAnalysis = newIndex != nullptr;
        bool analysisRecovered = reuseAnalysis;
        bool analysisOk = reuseAnalysis;
        std::vector<lsp::Diagnostic> diagnostics;

        if (!reuseAnalysis)
        {
            ClearAnalysisRecord(slot);

            std::string tempPath;
            {
                int counter;
                { std::lock_guard<std::mutex> lock(tempCounterMutex_); counter = tempFileCounter_++; }
                std::error_code tmpEc;
                std::filesystem::path tempDir = std::filesystem::temp_directory_path(tmpEc);
                std::string fileName = std::format("cflat_lsp_{}_{}_{}.cb", _getpid(), (int)slot, counter);
                tempPath = (tempDir / fileName).string();
            }

            {
                std::ofstream tmp(tempPath, std::ios::binary);
                if (!tmp)
                {
                    if (job.irRequest)
                    {
                        finishTiming();
                        SendViewFailure(job, "could not create analysis input");
                    }
                    return !job.irRequest;
                }
                tmp.write(text.data(), text.size());
            }

            newIndex = std::make_shared<LspSymbolIndex>();

            // Each backend slot is sticky across runs - reset before re-use.
            if (backendAnalyzed_[slot])
                backend->ResetForReanalysis();
            backendAnalyzed_[slot] = true;

            if (!filePath.empty())
            {
                std::filesystem::path fp(filePath);
                backend->SetSourceFileDir(fp.parent_path().string());
                backend->SetSourceDisplayName(fp.filename().string());  // make diagnostics point at the real document
            }
            else
            {
                backend->SetSourceDisplayName("");
            }

            backend->SetDiagnosticSink([&](const std::string& /*file*/, size_t line, size_t col, const std::string& msg, int severity)
            {
                lsp::Diagnostic diag;
                diag.range    = { { (int)line - 1, (int)col }, { (int)line - 1, (int)col + 1 } };
                diag.message  = msg;
                diag.severity = severity;
                diagnostics.push_back(diag);
            });
            // Faded hint regions reported during analysis (e.g. unreachable code). Positions
            // are document-relative (same text as the temp copy), so no remap is needed.
            backend->SetHintRegionSink([&](int sl, int sc, int el, int ec, const std::string& msg)
            {
                lsp::Diagnostic diag;
                diag.range    = { { sl - 1, sc }, { el - 1, ec } };
                diag.message  = msg;
                diag.severity = lsp::DiagnosticSeverityHint;
                diag.tags     = { lsp::DiagnosticTagUnnecessary };
                diagnostics.push_back(diag);
            });
            backend->SetSymbolSink(newIndex.get());
            backend->SetCppStrictNoexcept(cppStrictNoexcept_);
            backend->SetCppStandard(cppStandard_);
            backend->SetAnalyzeDebugInfo(job.analyzeDebugInfo);

            bool ok = false;
            llvm::CrashRecoveryContext crc;
            const auto analyzeStart = std::chrono::steady_clock::now();
            // An escaping exception takes the crash path below: dropped silently, the file would
            // never get a diagnostic.
            std::optional<std::string> thrown;
            bool recovered = crc.RunSafely([&]
            {
                try { ok = backend->Analyze(tempPath, importSearchDirs_, runtimeDir_); }
                catch (const CompilerAbortException&) { ok = false; } // already reported to the sink
                catch (const std::exception& e) { thrown = e.what(); }
                catch (...) { thrown = "unknown exception"; }
            }) && !thrown;
            if (job.irRequest)
                timings.analyzeMs = ElapsedMs(analyzeStart);
            analysisRecovered = recovered;
            analysisOk = ok;

            // CrashRecoveryContext can bypass C++ destructors. Finish explicitly here so a
            // crashed analysis cannot leave this worker's profiler active for the next job.
            // On a crash the skipped TimeTraceScope destructors leave the profiler stack
            // non-empty and timeTraceProfilerWrite would assert - discard immediately; on
            // success the guard writes at scope exit so view and optinfo emission is captured.
            if (!recovered)
                traceGuard.Finish(false);

            if (!recovered)
            {
                // Name the actual fault. CrashRecoveryContext::RetCode is the signal number on
                // POSIX and the SEH exception code on Windows; a generic wrapper here is what
                // kept the stack-overflow root cause of this crash class dark for so long.
                std::string cause = thrown ? *thrown : DescribeCrash(crc.RetCode);
                std::cerr << std::format("[lsp] compiler crash on slot {} analyzing '{}': {}\n",
                                         slot, filePath.empty() ? uri : filePath, cause);

                auto fresh = std::make_unique<LLVMBackend>();
                fresh->SetRuntimeDir(runtimeDir_);
                fresh->SetVerbose(verbose_);
                ApplyLocale(*fresh);
                backendPool_[slot] = std::move(fresh);
                backendAnalyzed_[slot] = false;
                backend = backendPool_[slot].get();

                lsp::Diagnostic crashDiag;
                crashDiag.range   = { {0, 0}, {0, 1} };
                crashDiag.message = "Internal compiler error during analysis: " + cause;
                diagnostics.push_back(crashDiag);
            }
            else
            {
                if (recovered && ok)
                    SetAnalysisRecord(slot, job, newIndex);
                backend->SetDiagnosticSink(nullptr);
                backend->SetHintRegionSink(nullptr);
                backend->SetSymbolSink(nullptr);
            }

            // Non-throwing remove: a child process spawned during analysis (clang-cl, for
            // C-interop signature extraction) can transiently hold an inherited handle to a
            // temp .cb, making removal fail with a sharing violation. The throwing overload
            // would escape this worker thread and call std::terminate; tolerate the failure
            // (the temp file lives in %TEMP% and is reaped later) instead of crashing.
            {
                std::error_code rmEc;
                std::filesystem::remove(tempPath, rmEc);
            }

            if (!filePath.empty())
            {
                newIndex->RemapFile(tempPath, filePath);
                newIndex->RemapFile(std::filesystem::path(tempPath).filename().string(), filePath);
                // The backend canonicalizes source paths (weakly_canonical) when recording
                // candidate/symbol files. On macOS $TMPDIR (/var/folders/...) is a symlink to
                // /private/var/..., so the recorded form differs from the raw tempPath and the
                // exact-match remaps above miss it - remap the resolved form too, else
                // file-scoped filters (e.g. unused-symbol hints) drop every entry.
                std::error_code canonEc;
                auto canonTemp = std::filesystem::weakly_canonical(tempPath, canonEc);
                if (!canonEc && canonTemp.string() != tempPath)
                    newIndex->RemapFile(canonTemp.string(), filePath);
            }

            // Last-known-good cache - kept global for now. Edits land sequentially in
            // practice (debounce + single editor); bulk sweeps don't use this index.
            //
            // A VIEW request (IR / assembly / optinfo) is excluded on purpose. It analyses
            // whatever document it was asked about, which is not necessarily the one being
            // edited - the IDE fires optinfo when the active editor changes, and it can
            // land on an imported or core file. Publishing that index here replaced the
            // editing document's symbols wholesale, and hover and go-to-definition went
            // dead for the file the user was actually in. Worse, a second optinfo on the
            // original file did NOT repair it: that request is served from the view cache,
            // so no analysis runs and nothing republishes. Only a real edit brought it back.
            if (!job.irRequest)
            {
                std::lock_guard<std::mutex> lock(indexMutex_);
                bool hasErrors    = !diagnostics.empty();
                size_t newCount   = newIndex->SymbolCount();
                size_t cachedCount = currentIndex_ ? currentIndex_->SymbolCount() : 0;
                bool keepCached   = hasErrors && newCount < cachedCount;

                if (!keepCached)
                    currentIndex_ = newIndex;
                else
                {
                    // Keep complete symbol definitions, but refresh variables for receiver
                    // completion. Copy-and-swap: readers hold shared_ptr snapshots of
                    // currentIndex_ without a lock, so never mutate the shared object.
                    auto merged = std::make_shared<LspSymbolIndex>(*currentIndex_);
                    merged->MergeVariablesFrom(*newIndex);
                    currentIndex_ = std::move(merged);
                    if (verbose_)
                        std::cerr << std::format("[lsp] keeping cached index ({} symbols) over partial parse ({} symbols)\n", cachedCount, newCount);
                }
            }

            // Occurrence-based unused-code hints (functions / locals / params / imports).
            // Suppressed while the file has errors: the candidate and use sets are then
            // incomplete (e.g. a call site in a half-typed region), which would produce
            // spurious "unused" hints mid-edit. Unreachable-code hints are unaffected -
            // they were already emitted by the backend during analysis.
            if (!filePath.empty())
            {
                bool hasError = false;
                for (const auto& d : diagnostics)
                    if (d.severity == lsp::DiagnosticSeverityError) { hasError = true; break; }
                if (!hasError)
                    AppendUnusedDiagnostics(*backendPool_[slot], text, filePath, *newIndex, diagnostics);
            }

            PublishDiagnostics(uri, diagnostics);
        }

        if (!job.irRequest)
            return true;

        if (job.irRequest->kind == "optinfo")
        {
            if (!analysisRecovered || !analysisOk)
            {
                finishTiming();
                LogViewTiming(job, timings, 0, 0, 0, 0);
                SendError(std::optional<nlohmann::json>{job.irRequest->id}, -32603,
                          "analysis failed: " + BuildViewError(diagnostics));
                return true;
            }
            std::vector<LLVMBackend::SourceFunction> sourceFunctions;
            for (const auto* range : newIndex->FunctionsIn(filePath))
                sourceFunctions.push_back({range->name, {range->startLine, range->endLine}});

            LLVMBackend::OptimizationInfo collected;
            const auto emitStart = std::chrono::steady_clock::now();
            if (!backend->CollectOptimizationInfo(job.irRequest->optLevel, sourceFunctions,
                                                  collected, job.irRequest->withRemarks))
            {
                timings.emitMs = ElapsedMs(emitStart);
                finishTiming();
                LogViewTiming(job, timings, 0, 0, collected.functions.size(), collected.remarks.size());
                SendError(std::optional<nlohmann::json>{job.irRequest->id}, -32603,
                          "could not collect optimization info");
                return true;
            }
            timings.emitMs = ElapsedMs(emitStart);
            timings.incremental = backend->LastOptimizedViewWasIncremental();
            finishTiming();
            auto response = BuildOptimizationInfoResponse(job, *backend, collected, timings);
            InsertCachedView(MakeViewCacheKey(uri, text, *job.irRequest), response);
            SendOptimizationInfoResult(job, std::move(response), timings);
            return true;
        }

        if (!analysisRecovered || !analysisOk)
        {
            finishTiming();
            SendViewResult(job, BuildViewError(diagnostics), {}, timings);
            return true;
        }

        std::string functionName;
        if (job.irRequest->function)
            functionName = *job.irRequest->function;
        else if (job.irRequest->line)
        {
            auto ranges = newIndex->FunctionsEnclosing(filePath, *job.irRequest->line);
            if (ranges.empty())
            {
                std::string displayName = std::filesystem::path(filePath).filename().string();
                finishTiming();
                SendViewResult(job, "; " + displayName + ":"
                    + std::to_string(*job.irRequest->line) + " has no function\n", {}, timings);
                return true;
            }
            functionName = ranges.front()->name;
        }

        std::string output;
        std::vector<LLVMBackend::LineMapping> mappings;
        const auto emitStart = std::chrono::steady_clock::now();
        bool emitted = backend->PrintModuleView(output, job.irRequest->kind,
                                                job.irRequest->optLevel, functionName,
                                                job.irRequest->wholeModule, &mappings);
        timings.emitMs = ElapsedMs(emitStart);
        timings.incremental = backend->LastOptimizedViewWasIncremental();
        if (!emitted)
        {
            finishTiming();
            SendViewFailure(job, "failed to emit " + job.irRequest->kind, timings);
            return true;
        }
        finishTiming();
        auto response = BuildViewResponse(job, std::move(output), std::move(mappings), timings);
        InsertCachedView(MakeViewCacheKey(uri, text, *job.irRequest), response);
        SendViewResult(job, std::move(response), timings);
        return true;
    }

    static std::string BuildViewError(const std::vector<lsp::Diagnostic>& diagnostics)
    {
        std::string text = "; compile errors - view unavailable";
        int count = 0;
        for (const auto& diagnostic : diagnostics)
        {
            if (diagnostic.severity != lsp::DiagnosticSeverityError || count >= 5)
                continue;
            text += "\n; " + diagnostic.message;
            ++count;
        }
        if (count == 0)
            text += "\n; analysis failed";
        return text;
    }

    void LogViewTiming(const AnalysisJob& job, const ViewTimings& timings,
                       size_t textSize, size_t mappingCount,
                       size_t functionCount, size_t remarkCount, bool cached = false)
    {
        // Timing is opt-in via CFLAT_VIEW_INC_TRACE only (not --verbose, which the VS Code debug
        // launch passes), so the extension's output window never shows view traces.
        if (!job.irRequest || std::getenv("CFLAT_VIEW_INC_TRACE") == nullptr) return;
        const auto& request = *job.irRequest;
        const std::string function = request.function.value_or("");
        std::cerr << std::format("[lsp] view kind={} opt={} fn='{}' analyze={}ms emit={}ms total={}ms",
                                 request.kind, request.optLevel, function,
                                 timings.analyzeMs, timings.emitMs, timings.totalMs);
        if (request.kind == "optinfo")
            std::cerr << std::format(" functions={} remarks={}", functionCount, remarkCount);
        else
            std::cerr << std::format(" text={}B mappings={}", textSize, mappingCount);
        std::cerr << std::format(" incremental={}", timings.incremental ? 1 : 0);
        if (cached)
            std::cerr << " cached=1";
        std::cerr << '\n';
    }

    nlohmann::json BuildViewResponse(const AnalysisJob& job, std::string text,
                                     const std::vector<LLVMBackend::LineMapping>& mappings,
                                     const ViewTimings& timings)
    {
        nlohmann::json mappingJson = nlohmann::json::array();
        for (const auto& mapping : mappings)
        {
            nlohmann::json entry = {
                {"srcLine", mapping.srcLine},
                {"start", mapping.viewStart},
                {"end", mapping.viewEnd}
            };
            if (!mapping.stack.empty())
            {
                entry["stack"] = nlohmann::json::array();
                for (const auto& frame : mapping.stack)
                    entry["stack"].push_back({
                        {"file", frame.file},
                        {"line", frame.line},
                        {"func", frame.func},
                        {"root", frame.root}
                    });
            }
            mappingJson.push_back(std::move(entry));
        }
        return {
            {"kind", job.irRequest->kind},
            {"text", std::move(text)},
            {"mappings", std::move(mappingJson)},
            {"timings", {
                {"analyzeMs", timings.analyzeMs},
                {"emitMs", timings.emitMs},
                {"totalMs", timings.totalMs},
                {"incremental", timings.incremental}
            }}
        };
    }

    void SendViewResult(const AnalysisJob& job, std::string text,
                        std::vector<LLVMBackend::LineMapping> mappings = {},
                        const ViewTimings& timings = {})
    {
        if (!job.irRequest) return;
        LogViewTiming(job, timings, text.size(), mappings.size(), 0, 0);
        SendResponse(std::optional<nlohmann::json>{job.irRequest->id},
                     BuildViewResponse(job, std::move(text), std::move(mappings), timings));
    }

    void SendViewResult(const AnalysisJob& job, nlohmann::json result,
                        const ViewTimings& timings)
    {
        if (!job.irRequest) return;
        size_t textSize = result.value("text", std::string{}).size();
        size_t mappingCount = result.value("mappings", nlohmann::json::array()).size();
        LogViewTiming(job, timings, textSize, mappingCount, 0, 0);
        SendResponse(std::optional<nlohmann::json>{job.irRequest->id}, std::move(result));
    }

    // Every "a response is owed" path funnels here, so route by kind: an optinfo caller
    // must never receive a view-shaped payload.
    void SendViewFailure(const AnalysisJob& job, const std::string& message,
                         const ViewTimings& timings = {})
    {
        if (!job.irRequest) return;
        if (job.irRequest->kind == "optinfo")
        {
            LogViewTiming(job, timings, 0, 0, 0, 0);
            SendError(std::optional<nlohmann::json>{job.irRequest->id}, -32603, message);
            return;
        }
        SendViewResult(job, "; view unavailable - " + message + "\n", {}, timings);
    }

    nlohmann::json BuildOptimizationInfoResponse(
        const AnalysisJob& job, const LLVMBackend& backend,
        const LLVMBackend::OptimizationInfo& collected,
        const ViewTimings& timings)
    {
        nlohmann::json functions = nlohmann::json::array();
        for (const auto& info : collected.functions)
        {
            nlohmann::json lines = nlohmann::json::array();
            for (const auto& line : info.lines)
                lines.push_back({
                    {"srcLine", line.srcLine},
                    {"irInstructions", line.irInstructions},
                    {"machineInstructions", line.machineInstructions},
                    {"inlined", line.inlined}
                });
            functions.push_back({
                {"name", info.name},
                {"symbol", SpellFunctionSymbol(backend, info.symbol)},
                {"startLine", info.startLine},
                {"endLine", info.endLine},
                {"irInstructions", info.irInstructions},
                {"machineInstructions", info.machineInstructions},
                {"bytes", info.bytes},
                {"stackBytes", info.stackBytes},
                {"spills", info.spills},
                {"reloads", info.reloads},
                {"inlinedInto", info.inlinedInto},
                {"eliminated", info.eliminated},
                {"lines", std::move(lines)}
            });
        }
        nlohmann::json costs = nlohmann::json::array();
        for (const auto& cost : collected.costs)
            costs.push_back({
                {"kind", cost.kind},
                {"detail", cost.detail},
                {"srcLine", cost.srcLine},
                {"bytes", cost.bytes},
                {"count", cost.count}
            });

        nlohmann::json remarks = nlohmann::json::array();
        for (const auto& remark : collected.remarks)
        {
            nlohmann::json args = nlohmann::json::object();
            for (const auto& arg : remark.args) args[arg.first] = arg.second;
            remarks.push_back({
                {"pass", remark.pass},
                {"name", remark.name},
                {"kind", remark.kind},
                {"message", remark.message},
                {"function", SpellFunctionSymbol(backend, remark.function)},
                {"file", remark.file},
                {"srcLine", remark.srcLine},
                {"srcColumn", remark.srcColumn},
                {"calleeName", SpellFunctionSymbol(backend, remark.calleeName)},
                {"calleeLine", remark.calleeLine},
                {"args", std::move(args)}
            });
        }

        nlohmann::json instantiations = nlohmann::json::array();
        for (const auto& group : collected.instantiations)
        {
            nlohmann::json symbols = nlohmann::json::array();
            for (const auto& raw : group.symbols)
            {
                LLVMBackend::TypeAndValue type;
                type.TypeName = raw;
                symbols.push_back(SpellType(backend, type));
            }
            instantiations.push_back({
                {"base", group.base},
                {"count", group.count},
                {"bytes", group.bytes},
                {"symbols", std::move(symbols)}
            });
        }

        return {
            {"optLevel", job.irRequest->optLevel},
            {"functions", std::move(functions)},
            {"costs", std::move(costs)},
            {"remarks", std::move(remarks)},
            {"remarksTruncated", collected.remarksTruncated},
            {"instantiations", std::move(instantiations)},
            {"timings", {
                {"analyzeMs", timings.analyzeMs},
                {"emitMs", timings.emitMs},
                {"totalMs", timings.totalMs},
                {"incremental", timings.incremental}
            }}
        };
    }

    void SendOptimizationInfoResult(const AnalysisJob& job, nlohmann::json result,
                                    const ViewTimings& timings)
    {
        if (!job.irRequest) return;
        size_t functions = result.value("functions", nlohmann::json::array()).size();
        size_t remarks = result.value("remarks", nlohmann::json::array()).size();
        LogViewTiming(job, timings, 0, 0, functions, remarks);
        SendResponse(std::optional<nlohmann::json>{job.irRequest->id}, std::move(result));
    }

    std::filesystem::path BeginTimeTrace(const AnalysisJob& job)
    {
        if (!timeTraceEnabled_) return {};

        uint64_t counter;
        {
            std::lock_guard<std::mutex> lock(traceMutex_);
            counter = traceCounter_++;
        }

        std::filesystem::path source = job.filePath.empty()
            ? std::filesystem::path(uriToFilePath(job.uri))
            : std::filesystem::path(job.filePath);
        std::string document = SanitizeTraceDocumentName(source.stem().string());
        auto path = traceDirectory_ /
            std::format("cflat-lsp-{}-{}-{}.time-trace.json", _getpid(), counter, document);
        llvm::timeTraceProfilerInitialize(500, "cflat-lsp");
        return path;
    }

    void FinishTimeTrace(const std::filesystem::path& path, bool writeFile)
    {
        if (path.empty() || !llvm::timeTraceProfilerEnabled()) return;

        if (!writeFile)
        {
            llvm::timeTraceProfilerCleanup();
            return;
        }

        bool written = false;
        if (auto error = llvm::timeTraceProfilerWrite(path.string(), ""))
            llvm::consumeError(std::move(error));
        else
            written = true;
        // Deliberately Cleanup, not FinishThread: nothing in cflat calls
        // timeTraceProfilerFinishThread, so the global instance list stays empty.
        llvm::timeTraceProfilerCleanup();

        if (!written)
        {
            std::cerr << std::format("[lsp] failed to write time trace '{}'\n", path.string());
            return;
        }

        std::lock_guard<std::mutex> lock(traceMutex_);
        tracePaths_.push_back(path);
        while (tracePaths_.size() > kMaxTimeTraces)
        {
            std::error_code removeEc;
            std::filesystem::remove(tracePaths_.front(), removeEc);
            tracePaths_.pop_front();
        }
        std::cerr << std::format("[lsp] time trace written to {}\n", path.string());
    }

    // Build faded "never used" hints by cross-referencing the declarations recorded
    // during analysis against an identifier-occurrence scan of the document. Only
    // declarations in this file are considered; the linkage/RAII guards were applied
    // at registration time (see UnusedCandidate). Underreports rather than misreports.
    void AppendUnusedDiagnostics(const LLVMBackend& backend, const std::string& text,
                                 const std::string& filePath,
                                 const LspSymbolIndex& index,
                                 std::vector<lsp::Diagnostic>& out)
    {
        auto counts = scanIdentifierOccurrences(text);

        auto addFaded = [&](int line1, int col0, int len, const std::string& msg)
        {
            lsp::Diagnostic d;
            d.range    = { { line1 - 1, col0 }, { line1 - 1, col0 + len } };
            d.message  = msg;
            d.severity = lsp::DiagnosticSeverityHint;
            d.tags     = { lsp::DiagnosticTagUnnecessary };
            out.push_back(std::move(d));
        };

        // Functions / locals / params declared in this file with no use beyond the
        // declaration itself (occurrence count of 1).
        auto isPlainIdentifier = [](const std::string& s) {
            if (s.empty() || std::isdigit((unsigned char)s[0])) return false;
            for (char c : s)
                if (!(std::isalnum((unsigned char)c) || c == '_')) return false;
            return true;
        };

        for (const auto& cand : index.Candidates())
        {
            if (cand.file != filePath) continue;
            if (cand.isExported || cand.hasDestructor) continue;
            if (cand.kind == SymbolKind::Function && cand.name == "main") continue;
            // Non-identifier names (operators, mangled forms) can never appear as a bare
            // token in the scan, so we cannot prove them unused - skip to stay sound.
            if (!isPlainIdentifier(cand.name)) continue;

            auto it = counts.find(cand.name);
            int n = (it != counts.end()) ? it->second : 0;
            if (n > 1) continue;  // referenced somewhere beyond its declaration

            std::string what = (cand.kind == SymbolKind::Function)
                ? backend.LocalizeMessage("function '{}' is never used", {cand.name})
                : backend.LocalizeMessage("'{}' is never used", {cand.name});
            addFaded(cand.line, cand.col, (int)cand.name.size(), what);
        }

        AppendUnusedImports(backend, text, filePath, index, counts, out);
    }

    // An `import "x.cb"` is flagged when none of the symbols that file defines are
    // referenced in this document. Caveat: a symbol used only transitively (never named
    // here) is invisible to the text scan, so a genuinely-needed import can be flagged;
    // the hint is faded and trivially dismissed. Unresolvable imports are left alone.
    void AppendUnusedImports(const LLVMBackend& backend, const std::string& text,
                             const std::string& filePath,
                             const LspSymbolIndex& index,
                             const std::unordered_map<std::string, int>& counts,
                             std::vector<lsp::Diagnostic>& out)
    {
        // Map each canonical defining-file to the set of names it defines.
        // canonCache avoids repeated canonical() syscalls for symbols that share a file.
        std::unordered_map<std::string, std::string> canonCache;
        auto canon = [&canonCache](const std::string& p) -> const std::string& {
            auto [it, inserted] = canonCache.emplace(p, std::string{});
            if (inserted)
            {
                std::error_code ec;
                auto c = std::filesystem::canonical(std::filesystem::path(p).lexically_normal(), ec);
                it->second = ec ? std::string{} : c.string();
            }
            return it->second;
        };

        std::unordered_map<std::string, std::vector<std::string>> namesByFile;
        for (const auto& [name, def] : index.Symbols())
        {
            if (def.file.empty() || def.file == filePath) continue;
            const std::string& key = canon(def.file);
            if (!key.empty()) namesByFile[key].push_back(name);
        }

        // Pre-split text into lines to avoid O(N^2) repeated scans in extractImportFilename.
        std::vector<std::string_view> lines;
        {
            const char* p = text.data(), *end = p + text.size(), *lstart = p;
            while (p != end)
            {
                if (*p == '\n') { lines.emplace_back(lstart, p - lstart); lstart = p + 1; }
                ++p;
            }
            lines.emplace_back(lstart, end - lstart);
        }

        for (int line = 0; line < (int)lines.size(); ++line)
        {
            // Parse the import filename directly from the pre-split line (O(1) per line).
            const std::string_view ln = lines[line];
            size_t i = 0;
            while (i < ln.size() && std::isspace((unsigned char)ln[i])) i++;
            if (ln.compare(i, 6, "import") != 0) continue;
            i += 6;
            while (i < ln.size() && std::isspace((unsigned char)ln[i])) i++;
            if (i >= ln.size() || ln[i] != '"') continue;
            i++;
            size_t fnStart = i;
            while (i < ln.size() && ln[i] != '"') i++;
            if (i >= ln.size()) continue;
            std::string fname(ln.substr(fnStart, i - fnStart));
            if (!fname.ends_with(".cb")) continue;

            std::string resolved = resolveImportPath(filePath, fname, importSearchDirs_, runtimeDir_);
            if (resolved.empty()) continue;
            auto it = namesByFile.find(canon(resolved));
            if (it == namesByFile.end() || it->second.empty()) continue;  // nothing to conclude

            bool anyUsed = false;
            for (const auto& nm : it->second)
            {
                auto cIt = counts.find(nm);
                if (cIt != counts.end() && cIt->second > 0) { anyUsed = true; break; }
            }
            if (anyUsed) continue;

            // Compute column range from the pre-split line (no extra scan).
            int startCol = 0, endCol = (int)ln.size();
            while (startCol < endCol && std::isspace((unsigned char)ln[startCol])) startCol++;
            lsp::Diagnostic d;
            d.range    = { { line, startCol }, { line, endCol } };
            d.message  = backend.LocalizeMessage("unused import '{}'", {fname});
            d.severity = lsp::DiagnosticSeverityHint;
            d.tags     = { lsp::DiagnosticTagUnnecessary };
            out.push_back(std::move(d));
        }
    }

    void PublishDiagnostics(const std::string& uri, const std::vector<lsp::Diagnostic>& diags)
    {
        nlohmann::json diagArray = nlohmann::json::array();
        for (const auto& d : diags)
            diagArray.push_back(lsp::diagnosticToJson(d));

        nlohmann::json notification = {
            {"jsonrpc", "2.0"},
            {"method",  "textDocument/publishDiagnostics"},
            {"params",  {
                {"uri",         uri},
                {"diagnostics", std::move(diagArray)}
            }}
        };
        loop_.Send(std::move(notification));
    }

    void SendResponse(const std::optional<nlohmann::json>& id, nlohmann::json result)
    {
        if (!id) return;
        nlohmann::json resp = {
            {"jsonrpc", "2.0"},
            {"id",      *id},
            {"result",  std::move(result)}
        };
        loop_.Send(std::move(resp));
    }

    void SendError(const std::optional<nlohmann::json>& id, int code, const std::string& message)
    {
        if (!id) return;
        loop_.Send({
            {"jsonrpc", "2.0"},
            {"id", *id},
            {"error", {{"code", code}, {"message", message}}}
        });
    }

    std::shared_ptr<LspSymbolIndex> GetCurrentIndex()
    {
        std::lock_guard<std::mutex> lock(indexMutex_);
        return currentIndex_;
    }

    // -----------------------------------------------------------------------
    // Members
    // -----------------------------------------------------------------------

    JsonRpcLoop loop_;
    std::filesystem::path LocaleDirectory() const
    {
        return std::filesystem::path(runtimeDir_) / "locales";
    }

    void ApplyLocale(LLVMBackend& backend) const
    {
        backend.SetLocale(diagnosticLocale_);
        backend.SetLocaleDirectory(LocaleDirectory().string());
        backend.LoadLocale(verbose_);
    }

    std::string runtimeDir_;
    std::string diagnosticLocale_ = "en";
    bool localeFromEnvironment_ = false;
    std::vector<std::string> importSearchDirs_;
    // Mirrors the compiler's --cpp-strict-noexcept: a workspace built with it must see the
    // throw gate as an editor error on every potentially-throwing C++ call.
    bool cppStrictNoexcept_ = false;
    std::string cppStandard_ = "c++20";

    std::mutex docsMutex_;
    std::unordered_map<std::string, OpenDocument> docs_;

    std::mutex viewUrisMutex_;
    std::set<std::string> viewUris_;

    // Backend pool - one LLVMBackend per slot. Workers check out a free slot,
    // run analysis, and return it. backendAnalyzed_[slot] tracks whether
    // ResetForReanalysis is needed before the next run on that slot.
    unsigned int poolSize_ = 1;
    std::vector<std::unique_ptr<LLVMBackend>> backendPool_;
    std::vector<bool> backendAnalyzed_;  // sized to poolSize_ in the constructor; tracks per-slot reset need
    std::vector<AnalysisRecord> analysisRecords_;
    mutable std::mutex analysisRecordMutex_;
    std::unordered_multimap<InFlightAnalysisKey, size_t, InFlightAnalysisKeyHash> inFlightAnalyses_;
    std::vector<size_t> freeBackends_;
    std::mutex backendMutex_;
    std::condition_variable backendCV_;

    std::mutex tempCounterMutex_;
    int tempFileCounter_ = 0;

    static constexpr size_t kMaxTimeTraces = 64;
    bool timeTraceEnabled_ = false;
    std::filesystem::path traceDirectory_;
    uint64_t traceCounter_ = 0;
    std::deque<std::filesystem::path> tracePaths_;
    std::mutex traceMutex_;

    // Job queue - every analysis (immediate or debounced) lands here.
    std::deque<AnalysisJob> jobQueue_;
    std::mutex jobMutex_;
    std::condition_variable jobCV_;
    bool stopWorkers_ = false;
    std::vector<llvm::thread> workers_;  // llvm::thread: explicit (large) stack size

    // Per-URI generation counter - older jobs for the same URI are dropped.
    std::mutex uriGenMutex_;
    std::unordered_map<std::string, uint64_t> uriGeneration_;

    std::mutex indexMutex_;
    std::shared_ptr<LspSymbolIndex> currentIndex_;

    std::deque<ViewCacheEntry> viewCache_;
    std::mutex viewCacheMutex_;

    std::thread debounceThread_;
    std::mutex debounceMutex_;
    std::condition_variable debounceCV_;
    uint64_t debounceGeneration_ = 0;
    bool stopDebounce_ = false;
    std::string pendingUri_;
    std::string pendingFilePath_;
    std::string pendingText_;

    bool verbose_ = false;
    bool shutdownReceived_ = false;
};

} // anonymous namespace

std::string FindEnclosingNamespaceName(const std::string& text, int line, int character)
{
    return findEnclosingNamespaceName(text, line, character);
}

int RunLspServer(int argc, char* argv[])
{
    operatorlevel::keepAll = true;
    int protocolFd = _dup(_fileno(stdout));
    _setmode(protocolFd, _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
    // stdout is reserved for the JSON-RPC channel (written via _write(protocolFd_)).
    // Redirect anything that writes to std::cout - LSP verbose logs and backend
    // diagnostics under -v - to stderr so it cannot corrupt the protocol stream.
    std::cout.rdbuf(std::cerr.rdbuf());

    // Prevent child processes (e.g. clang-cl spawned for C-interop signature extraction)
    // from inheriting the JSON-RPC pipe handles. _dup and the CRT std fds are inheritable
    // by default on Windows; an inherited protocol handle silently breaks the LSP channel
    // when the child runs, taking the server down with it.
#if defined(_WIN32)
    auto clearInherit = [](int fd)
    {
        intptr_t h = _get_osfhandle(fd);
        if (h != -1) SetHandleInformation((HANDLE)h, HANDLE_FLAG_INHERIT, 0);
    };
    clearInherit(protocolFd);
    clearInherit(_fileno(stdin));
    clearInherit(_fileno(stdout));
#else
    // POSIX: keep the JSON-RPC fd from leaking into spawned children.
    fcntl(protocolFd, F_SETFD, FD_CLOEXEC);
#endif

    if (!getenv("CFLAT_LSP_NO_CRC")) llvm::CrashRecoveryContext::Enable();

    std::string runtimeDir = GetExeDir();

    bool verbose = false;
    std::vector<std::string> importDirs;
    unsigned int poolSizeOverride = 0;
    bool ftimeTrace = false;
    bool cppStrictNoexcept = false;
    std::string cppStandard = "c++20";
    for (int i = 0; i < argc; ++i)
    {
        std::string_view arg(argv[i]);
        if (arg == "--verbose" || arg == "-v")
            verbose = true;
        else if ((arg == "--import-dir" || arg == "-i") && i + 1 < argc)
            importDirs.push_back(argv[++i]);
        else if (arg == "--lsp-pool-size" && i + 1 < argc)
        {
            int v = std::atoi(argv[++i]);
            if (v > 0) poolSizeOverride = (unsigned int)v;
        }
        else if (arg == "-ftime-trace" || arg == "--ftime-trace")
            ftimeTrace = true;
        else if (arg == "--cpp-strict-noexcept")
            cppStrictNoexcept = true;
        else if (arg == "--cpp-std" && i + 1 < argc)
            cppStandard = argv[++i];
    }

    if (!LLVMBackend::IsValidCppStandard(cppStandard))
    {
        std::cerr << "[lsp] invalid --cpp-std value; accepted values: c++17, c++20, c++23, c++26, "
                     "gnu++17, gnu++20, gnu++23, gnu++26\n";
        return 2;
    }

    if (verbose) std::cerr << "[lsp] server starting\n";
    LspServer server(protocolFd, runtimeDir, importDirs, verbose, poolSizeOverride, ftimeTrace,
                     cppStrictNoexcept, cppStandard);
    if (verbose) std::cerr << "[lsp] entering Run()\n";
    server.Run();
    if (verbose) std::cerr << "[lsp] Run() returned\n";
    return 0;
}
