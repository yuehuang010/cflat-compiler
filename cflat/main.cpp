// main.cpp : This file contains the 'main' function. Program execution begins and ends there.
//

// Route the C++ allocator through mimalloc. The header defines operator new/delete and MUST be
// included in exactly one TU; this is that TU. The static triplet links it into the exe, so
// nothing extra ships. C malloc/free stays on the CRT - consistent, since nothing crosses.
#ifdef CFLAT_USE_MIMALLOC
#include <mimalloc-new-delete.h>
#endif

#include <iostream>
#include <fstream>
#include <filesystem>
#include <stdlib.h>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <cstdio>
#ifdef _WIN32
#include <io.h>
#define CFLAT_DUP _dup
#define CFLAT_DUP2 _dup2
#define CFLAT_FILENO _fileno
#define CFLAT_CLOSE _close
#else
#include <unistd.h>
#define CFLAT_DUP dup
#define CFLAT_DUP2 dup2
#define CFLAT_FILENO fileno
#define CFLAT_CLOSE close
#endif

#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/Support/TimeProfiler.h>
#pragma warning(pop)

#include "LLVMBackend.h"
#include "PredictionTables.h"
#include "CompilerManager.h"
#include "ArgParser.h"
#include "SymbolQuery.h"
#include "Version.h"
#include "LspServer.h"
#include "WinmdExtract.h"
#include "WinmdEmit.h"
#include "WinmdSignature.h"


/*
    The local cache root, <exe dir>/.cflat, or "" when the exe directory is unknown.
    GetExeDir() returns "" when the platform lookup fails (null _get_pgmptr, a chroot with no
    /proc), and a bare concatenation would then yield the literal filesystem root "/.cflat" -
    a live create/delete target that passes every guard. Callers must treat "" as "skip".
*/
static std::string LocalCacheDir()
{
    std::string exeDir = GetExeDir();
    if (exeDir.empty()) return {};
    return exeDir + "/.cflat";
}

// Compare two cache roots as normalised paths: on Windows the per-user root uses backslashes
// while the local root is built with '/', so a raw string compare misses the same directory.
static bool SameCacheRoot(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty()) return false;
    return std::filesystem::path(a).lexically_normal() == std::filesystem::path(b).lexically_normal();
}

static std::optional<IsolatedPolicy> ConfigureIsolatedMode(LLVMBackend& compiler,
                                                           const ArgParser& args)
{
    auto path = args.getOption("isolated");
    if (!path)
    {
        if (args.getOption("isolated-manifest"))
            compiler.ReportIsolatedPolicyError(
                "policy-restricted-language: --isolated-manifest requires --isolated");
        return std::nullopt;
    }
#if defined(__linux__)
    // Isolated enforcement is verified on macOS and Windows hosts; Linux is still pending.
    compiler.ReportIsolatedPolicyError(std::format(
        "policy-output-unsupported: --isolated is not supported on this host platform yet "
        "(verified on macOS and Windows only) (policy '{}')", *path));
    return std::nullopt;
#endif
    if (!compiler.LoadIsolatedPolicy(*path)) return std::nullopt;

    auto reject = [&](const char* category, const std::string& conflict) {
        compiler.ReportIsolatedPolicyError(std::format("{}: {} (policy '{}')", category, conflict, *path));
    };
    if (args.hasFlag("run"))
        reject("policy-restricted-language", "--isolated cannot be combined with --run");
    if (args.getOption("output"))
    {
        bool nativeMacArm64 = false;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        auto platform = args.getOption("platform").value_or("macos");
        nativeMacArm64 = platform == "macos" || platform == "macos-arm64";
#endif
        if (!nativeMacArm64)
            reject("policy-output-unsupported", "isolated -o is supported only on native macOS arm64");
    }
    if (args.getOption("isolated-manifest") && args.hasFlag("check")
        && args.positionalCount() > 1)
        reject("policy-restricted-language",
               "--isolated-manifest cannot be combined with multi-file --check");
    if (args.hasFlag("asan"))
        reject("policy-restricted-language", "--isolated cannot be combined with --asan");
    if (args.hasFlag("heap-audit"))
        reject("policy-restricted-language", "--isolated cannot be combined with --heap-audit");

    for (size_t i = 0; i < args.positionalCount(); ++i)
    {
        auto ext = std::filesystem::path(*args.getPositional(i)).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".c")
            reject("policy-restricted-language", "--isolated cannot be combined with a positional .c input");
    }
    if (!args.getMultiOption("c-include").empty() || !args.getMultiOption("c-lib").empty()
        || !args.getMultiOption("c-define").empty() || !args.getMultiOption("framework").empty())
        reject("policy-restricted-language", "--isolated cannot be combined with native interop options");

    return compiler.GetIsolatedPolicy();
}

// Cheap text hint (not a parse): does this source, or a .cb it imports by path, name a C/C++ header?
// Only used to decide whether to start the macOS SDK lookup early; a miss just leaves the lookup
// synchronous, so a wrong answer costs time, never correctness.
static bool SourceImportsHeader(const std::filesystem::path& path, const std::vector<std::string>& importDirs,
                                std::unordered_set<std::string>& seen)
{
    if (seen.size() >= 64 || !seen.insert(path.lexically_normal().string()).second) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<std::filesystem::path> imported;
    std::string line;
    for (size_t n = 0; n < 4096 && std::getline(in, line); ++n)
    {
        const size_t at = line.find("import");
        if (at == std::string::npos) continue;
        static const char* const kExt[] = { ".h\"", ".hpp\"", ".hh\"", ".hxx\"" };
        for (const char* ext : kExt)
            if (line.find(ext, at) != std::string::npos) return true;
        const size_t end = line.find(".cb\"", at);
        const size_t open = end == std::string::npos ? end : line.rfind('"', end);
        if (open != std::string::npos && open > at) imported.push_back(line.substr(open + 1, end + 3 - open - 1));
    }
    // Core files resolve next to the compiler, not here, so they add no reads.
    for (const auto& name : imported)
    {
        if (SourceImportsHeader(path.parent_path() / name, importDirs, seen)) return true;
        for (const std::string& dir : importDirs)
            if (SourceImportsHeader(std::filesystem::path(dir) / name, importDirs, seen)) return true;
    }
    return false;
}

int main(int argc, char* argv[])
{
    // Pin the build stamp to the binary that is running: a long-lived process (the LSP server)
    // must not stamp its harvests with a later rebuild's stamp read on first use.
    if (LLVMBackend::CacheBuildStampEnabled()) LLVMBackend::CompilerBuildStamp();
    if (argc >= 2 && std::string_view(argv[1]) == "lsp")
        return RunLspServer(argc - 2, argv + 2);

    CompilerManager::Instance().InstallCrashHandlers(argc, argv);
    // Deliberate crash to check the bug-report block by hand: segv | abort | fatal.
    if (const char* crash = std::getenv("CFLAT_DEBUG_CRASH"))
    {
        const std::string_view kind = crash;
        if (kind == "segv") { volatile int* p = nullptr; *p = 1; }
        if (kind == "abort") std::abort();
        if (kind == "fatal") llvm::report_fatal_error("CFLAT_DEBUG_CRASH=fatal");
    }

#if defined(_WIN32)
    // Route CRT assert/error/warning reports to stderr instead of a popup dialog.
    for (int crtMode : {_CRT_ASSERT, _CRT_ERROR, _CRT_WARN})
    {
        _CrtSetReportMode(crtMode, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(crtMode, _CRTDBG_FILE_STDERR);
    }
#endif

    ArgParser args;
    args.addPositional("filename", "Source file to compile");
    args.addOption("output", 'o', "Output native executable path (.exe)");
    args.addFlag("force", 'B', "Rebuild even when the -o output is up to date");
    args.addOption("out-lli", 'l', "Output LLVM IR file path (.ll)");
    args.addOption("out-asm", 0, "Output host-target assembly file path (.s)");
    args.addOption("bitcode", 'b', "Output bitcode file path (.bc)");
    args.addOption("isolated", 0, "Validate against a restricted compiler policy JSON file");
    args.addOption("isolated-manifest", 0, "Write a digest-bound isolated compilation manifest JSON sidecar");
    args.addFlag("debug-info", 'g', "Emit DWARF debug information");
    args.addOption("subsystem", 0, "Windows PE subsystem for -o: console (default) or windows (GUI, no console window)");
    args.addFlag("asan", 0, "Instrument with AddressSanitizer and link the asan runtime (pair with -g for source-line reports). Alias: -fsanitize=address");
    args.addFlag("sanitize-ownership", 0, "Debug-only ownership sanitizer (M1): instrument dereferences of moved-from owning pointer locals and report 'value moved at L:C, dereferenced after move at L:C' at runtime, then abort. Implies -g. Spellings: --sanitize=ownership, -fsanitize=ownership.");
    args.addFlag("heap-audit", 0, "Instrument the program with the HeapAudit leak oracle: auto-import diagnostic/heap_audit.cb, enable it at main entry, and report still-live allocations at every return. Report-only - leaks print to stderr but do not change the exit code or abort. No double-free detection; use --asan for double-free/use-after-free. Requires -o (links a C diagnostic object).");
    args.addFlag("run", 0, "JIT-compile and run the program in-process without writing an exe to disk. Entry must be 'int main()' or 'int main(int argc, char** argv)'; arguments after a bare '--' are passed as argv[1..]. The process exit code is the program's exit code. Read-only: cannot be combined with -o, -l/--out-lli, --out-asm, or -b/--bitcode.");
    args.addMultiOption("define", 'D', "Define a global compile-time macro readable by `if const` and by expressions: -DNAME (=1) or -DNAME=value. An integer literal value becomes an integer macro typed as that literal is in source, anything else a string macro. A later -D of the same name overwrites an earlier one. Builtin macros (__PLATFORM__, __WINDOWS__, ...) cannot be redefined, and .cb sources can neither add nor change a define");
    args.addMultiOption("import-dir", 'i', "Directory to search for imported modules (repeatable; searched in order, first match wins)");
    // Default target platform = native host OS. --platform overrides it for
    // cross-compilation (e.g. macos Mach-O emission from a Windows/WSL host).
#if defined(_WIN32)
    args.addOption("platform", 'p', "Target platform: win64 (native default), win32, linux, or macos (arm64 Mach-O cross-compile)", "win64");
#elif defined(__APPLE__)
    args.addOption("platform", 'p', "Target platform: macos (native default, arm64 Mach-O), linux, win64, or win32", "macos");
#else
    args.addOption("platform", 'p', "Target platform: linux (native default), win64, win32, or macos (arm64 Mach-O cross-compile)", "linux");
#endif
    args.addFlag("verbose", 'v', "Print detailed diagnostic messages during compilation");
    args.addOption("locale", 0, "Diagnostic locale (default: en; CFLAT_LOCALE is used when omitted; pseudo prints source templates)");
    args.addOption("locale-dir", 0, "Directory containing diagnostic locale JSON files (default: <compiler>/locales)");
    args.addOption("update-locale", 0, "Collect localized templates during compilation and update <locale>.json under --locale-dir");
    args.addFlag("O0", '0', "No optimization (default)");
    args.addFlag("O1", '1', "Optimize for speed (level 1)");
    args.addFlag("O2", '2', "Optimize for speed (level 2)");
    args.addOption("xthread-scan", 0, "Cross-thread sharing scan level 1..3 (default off). Prints [xthread] reports to stdout for non-atomic/unguarded struct fields shared across a thread spawn. 1=borrowed ctx, 2=+ptr handoff, 3=+any struct-ptr call arg");
    args.addFlag("check", 0, "Check one or more source files for errors without emitting any output (batch)");
    args.addFlag("grammar", 0, "Validate the grammar (parse only) of one or more source files; add -v to print the full parse-tree rule stack");
    args.addFlag("no-runtime", 0, "Do not auto-import core/runtime.cb");
    args.addFlag("no-opt", 0, "Disable baseline passes (sroa, mem2reg, instcombine, simplifycfg)");
    args.addFlag("nologo", 0, "Hide progress and summary messages (PASS/Checked/Emitted)");
    args.addFlag("ftime-trace", 0, "Write compilation time trace to <input>.time-trace.json");
    args.addMultiOption("c-include", 0, "Header search directory for C library bindings (repeatable)");
    args.addMultiOption("c-lib", 0, "Prebuilt C import library (.lib) to link (repeatable)");
    args.addMultiOption("framework", 0, "macOS framework to link, e.g. AppKit (repeatable; mirrors `import framework`)");
    args.addMultiOption("c-define", 0, "Preprocessor define passed to all clang-cl C compiles/dumps, e.g. NAME or NAME=val (repeatable)");
    args.addOption("vcpkg-exe", 0, "Explicit path to vcpkg.exe (overrides VS-bundled / VCPKG_ROOT / PATH discovery)");
    args.addOption("vcpkg-manifest", 0, "Explicit vcpkg.json path (skips upward walk from the source file)");
    args.addOption("vcpkg-triplet", 0, "vcpkg triplet (default derived from --platform: x64-windows / x86-windows)");
    args.addFlag("vcpkg-no-install", 0, "Do not run 'vcpkg install'; error out if a package-vcpkg port is not already installed");
    args.addOption("nuget-packages-dir", 0, "Explicit NuGet global packages folder (overrides NUGET_PACKAGES / %USERPROFILE%\\.nuget\\packages discovery)");
    args.addFlag("nuget-no-install", 0, "Do not download NuGet packages; error out if a package-nuget package is not already in the packages folder");
    args.addFlag("init", 0, "Populate %USERPROFILE%\\.cflat\\ cache with linker paths, core bitcode, and the compiler path, then exit");
    args.addFlag("init-local", 0, "Populate <exe dir>/.cflat cache instead of the per-user cache, then exit; later compiles from this exe pick it up automatically");
    args.addFlag("init-clear", 0, "Delete BOTH the per-user (%USERPROFILE%\\.cflat / ~/.cflat) and local (<exe dir>/.cflat) cache directories and exit; re-run --init/--init-local afterward to repopulate");
    args.addFlag("init-clear-local", 0, "Delete only the <exe dir>/.cflat cache directory and exit; leaves the per-user cache alone");
    args.addFlag("init-prune", 0, "Same as --init, then delete cache generations this build cannot read (cheaders/v<N> of another cache version, runtime/<hash> of other core sources), then exit");
    args.addFlag("init-local-prune", 0, "Same as --init-local, then delete cache generations this build cannot read from <exe dir>/.cflat, then exit");
    args.addFlag("print-supported-cpus", 0, "List the target CPUs accepted by --cpu/--tune for the active --platform, then exit");
    args.addFlag("print-host-cpu", 0, "Print the LLVM name of the host CPU (what --cpu native resolves to), then exit");
    args.addOption("cpu", 0, "Target CPU for code generation (name from --print-supported-cpus, or 'native'); sets ISA features + tuning", "");
    args.addOption("tune", 0, "Tune scheduling for this CPU without changing the instruction set (name or 'native')", "");
    args.addFlag("no-cache", 0, "Bypass the core bitcode cache and reparse core libraries from source");
    args.addFlag("error-on-cpp-reparse", 0, "Fail the compile when a C/C++ translation unit (header group, C header, imported .c/.cpp extraction or object compile) is parsed more than once. A cache hit is not a parse, so the check holds on a cold or warm cache. -v logs each parse as 'clang parse:'");
    args.addFlag("cpp-strict-noexcept", 0, "Refuse calls to C++ functions that may throw (no noexcept specification). Default follows clang: the call is allowed and an escaping exception terminates the program");
    args.addOption("cpp-std", 0, "C++ standard for every C++ import (c++17, c++20, c++23, c++26, gnu++17, gnu++20, gnu++23, gnu++26; default: c++20)", "c++20");
    args.addMultiOption("symbol", 0, "Look up one or more symbols (IDE-style quick search) and exit. An exact name match prints detailed info (kind, signature, location, members); a miss suggests the closest symbols. Indexes the positional source file if given, otherwise the whole core library");
    args.addMultiOption("symbol-dump", 0, "Dump symbol info for source elements, then exit (repeatable). Selector: line:<n>, line:<a>-<b>, or function:<name>. Requires a positional source file");
    args.addMultiOption("symbol-dump-ir", 0, "Dump unoptimized LLVM IR for a selector, then exit (repeatable). Selector: module, line:<n>, or function:<name>. Requires a positional source file");
    args.addMultiOption("symbol-dump-opt", 0, "Dump optimized LLVM IR for a selector, then exit (repeatable). Selector: module, line:<n>, or function:<name>. Requires a positional source file");
    args.addOption("dump-manifest", 0, "Write the merged Win32 manifest XML (exactly what is embedded as the RT_MANIFEST resource) to the given file, or to stdout with '-'. Works with --check");
    args.addOption("dump-app-info", 0, "Write the `application` declaration's fields, plus the Win32 VERSIONINFO string table or the macOS Info.plist for the target, to the given file, or to stdout with '-'. Works with --check");
    args.addOption("dump-winmd", 0, "Read a WinRT metadata file (.winmd) into the projection model and dump it (diagnostic), then exit");
    args.addOption("emit-winmd", 0, "After compiling, write this program's [winrt] interfaces and classes to the given .winmd file");
    args.addFlag("winmd-sig-selftest", 0, "Validate the WinRT parameterized-type signature encoder and PIID derivation against reference IIDs, then exit");
    args.addOption("winmd-instantiate", 0, "Import the given .winmd and instantiate well-known parameterized interfaces (IVector<i32>, IReference<i32>, ...), checking each derived PIID + vtable shape, then exit");

    if (!args.parse(argc, argv))
    {
        if (!args.getError().empty())
            std::cout << args.getError() << "\n";
        return 1;
    }

    // Whole-output dependency manifests are consulted before runtime discovery, parsing, or
    // compiler construction. Read-only and non-executable modes deliberately bypass this path.
    const bool manifestEligible = args.getOption("output").has_value()
        && !args.showVersion()
        && !args.hasFlag("run") && !args.hasFlag("check") && !args.hasFlag("grammar")
        && !args.hasFlag("init") && !args.hasFlag("init-local")
        && !args.hasFlag("init-clear") && !args.hasFlag("init-clear-local")
        && !args.hasFlag("init-prune") && !args.hasFlag("init-local-prune")
        && !args.hasFlag("print-supported-cpus") && !args.hasFlag("print-host-cpu")
        && !args.hasFlag("winmd-sig-selftest")
        && !args.getOption("dump-winmd") && !args.getOption("winmd-instantiate")
        && !args.getOption("out-lli") && !args.getOption("out-asm")
        && !args.getOption("bitcode") && args.getMultiOption("symbol").empty()
        && args.getMultiOption("symbol-dump").empty()
        && args.getMultiOption("symbol-dump-ir").empty()
        && args.getMultiOption("symbol-dump-opt").empty();
    if (manifestEligible && !args.hasFlag("force"))
    {
        std::string effectiveOutput = *args.getOption("output");
#if defined(_WIN32)
        auto platform = args.getOption("platform").value_or("win64");
        if ((platform == "win32" || platform == "win64")
            && !std::filesystem::path(effectiveOutput).has_extension())
            effectiveOutput += ".exe";
#endif
        if (LLVMBackend::IsOutputUpToDate(effectiveOutput, args.normalizedArguments()))
        {
            std::cout << std::format("up to date: {}\n", *args.getOption("output"));
            return 0;
        }
    }

    if (args.showVersion())
    {
        std::cout << CFLAT_VERSION_STRING "\n";
        return 0;
    }

    // Locate runtime.cb next to this executable (needed for lld-link discovery too).
    std::string runtimeDir = GetExeDir();
    std::string diagnosticLocale = args.getOption("locale").value_or("");
    std::string diagnosticLocaleSource = "--locale";
    if (diagnosticLocale.empty())
    {
        if (const char* envLocale = std::getenv("CFLAT_LOCALE"); envLocale && *envLocale)
        {
            diagnosticLocale = envLocale;
            diagnosticLocaleSource = "CFLAT_LOCALE";
        }
    }
    const bool diagnosticLocaleRequested = !diagnosticLocale.empty();
    if (diagnosticLocale.empty())
        diagnosticLocale = "en";
    std::string diagnosticLocaleDir = args.getOption("locale-dir").value_or(
        (std::filesystem::path(runtimeDir) / "locales").string());

    // A locale the user ASKED for must exist. Loading an absent catalog leaves the message
    // map empty and every diagnostic falls back to its English source template - silently,
    // so the flag looks ignored rather than wrong. Only an explicit request is checked; the
    // "en" default and the LSP's client-locale resolution already pick an existing catalog.
    // 'pseudo' is a mode rather than a catalog, so it needs no file.
    if (diagnosticLocaleRequested && diagnosticLocale != "pseudo")
    {
        std::error_code localeEc;
        const auto catalogPath =
            std::filesystem::path(diagnosticLocaleDir) / (diagnosticLocale + ".json");
        if (!std::filesystem::exists(catalogPath, localeEc))
        {
            std::vector<std::string> available{"pseudo"};
            for (const auto& entry : std::filesystem::directory_iterator(diagnosticLocaleDir, localeEc))
                if (entry.path().extension() == ".json")
                    available.push_back(entry.path().stem().string());
            std::sort(available.begin(), available.end());
            std::string joined;
            for (size_t i = 0; i < available.size(); ++i)
            {
                if (i) joined += ", ";
                joined += available[i];
            }
            std::cout << std::format(
                "Error: {} '{}' has no catalog at '{}'. Available: {}\n",
                diagnosticLocaleSource, diagnosticLocale, catalogPath.string(), joined);
            return 1;
        }
    }
    auto updateLocale = args.getOption("update-locale");

    // --init / --init-local / --init-clear / --init-clear-local and the two prune forms are
    // mutually exclusive; refuse rather than guessing which one was meant.
    {
        std::vector<std::string> initFlagsSeen;
        for (const char* f : {"init", "init-local", "init-clear", "init-clear-local",
                              "init-prune", "init-local-prune"})
            if (args.hasFlag(f))
                initFlagsSeen.push_back(f);
        if (initFlagsSeen.size() > 1)
        {
            std::string joined;
            for (size_t i = 0; i < initFlagsSeen.size(); ++i)
            {
                if (i) joined += ", ";
                joined += "--" + initFlagsSeen[i];
            }
            std::cout << std::format("Error: {} cannot be combined. Pass exactly one of --init, --init-local, --init-clear, --init-clear-local, --init-prune, --init-local-prune.\n", joined);
            return 1;
        }
    }

    if (args.hasFlag("init-clear-local"))
    {
        std::string localDir = LocalCacheDir();
        if (const char* envDir = std::getenv("CFLAT_CACHE_DIR"); envDir && *envDir)
            std::cout << std::format("Note: CFLAT_CACHE_DIR={} is set; it is not touched by --init-clear-local.\n", envDir);
        if (localDir.empty())
        {
            std::cout << "local cache: (could not determine the local cache path; the executable directory is unknown)\n";
            return 0;
        }
        std::cout << std::format("cache dir: {}\n", localDir);
        bool ok = LLVMBackend::ClearCacheDir(localDir, args.hasFlag("verbose"), "local");
        return ok ? 0 : 1;
    }

    if (args.hasFlag("init-clear"))
    {
        if (const char* envDir = std::getenv("CFLAT_CACHE_DIR"); envDir && *envDir)
            std::cout << std::format("Note: CFLAT_CACHE_DIR={} is set; it is not touched by --init-clear.\n", envDir);

        std::string localDir = LocalCacheDir();
        std::string userDir = LLVMBackend::GetUserCacheDir();
        bool verbose = args.hasFlag("verbose");
        bool ok = true;

        if (localDir.empty())
        {
            std::cout << "local cache: (could not determine the local cache path; the executable directory is unknown)\n";
        }
        else
        {
            std::cout << std::format("cache dir: {}\n", localDir);
            if (!LLVMBackend::ClearCacheDir(localDir, verbose, "local"))
                ok = false;
        }

        if (userDir.empty())
        {
            std::cout << "per-user cache: (could not determine path; HOME/USERPROFILE not set)\n";
        }
        else if (!SameCacheRoot(userDir, localDir))
        {
            std::cout << std::format("cache dir: {}\n", userDir);
            if (!LLVMBackend::ClearCacheDir(userDir, verbose, "per-user"))
                ok = false;
        }

        return ok ? 0 : 1;
    }

    const bool pruneLocal = args.hasFlag("init-local-prune");
    if (args.hasFlag("init-local") || pruneLocal)
    {
        std::string localDir = LocalCacheDir();
        if (localDir.empty())
        {
            std::cout << "Error: could not determine the local cache path; the executable directory is unknown.\n";
            return 1;
        }
        if (std::error_code ec = llvm::sys::fs::create_directories(localDir); ec)
        {
            std::cout << std::format("Error: could not create local cache directory {}: {} ({})\n", localDir, ec.message(), ec.value());
            return 1;
        }
        // create_directories succeeds on an existing read-only directory, so probe with a real
        // write; otherwise --init-local exits 0 having written nothing but warnings.
        {
            std::string probePath = (std::filesystem::path(localDir) / ".cflat-write-probe").string();
            std::error_code probeEc;
            {
                llvm::raw_fd_ostream probe(probePath, probeEc, llvm::sys::fs::OF_Text);
                if (!probeEc)
                {
                    probe << "probe\n";
                    probe.close();
                    if (probe.has_error())
                    {
                        probeEc = probe.error();
                        probe.clear_error();
                    }
                }
            }
            if (probeEc)
            {
                std::cout << std::format("Error: local cache directory {} is not writable: {} ({})\n",
                                         localDir, probeEc.message(), probeEc.value());
                return 1;
            }
            std::error_code rmEc;
            std::filesystem::remove(probePath, rmEc);
        }
        LLVMBackend::SetCacheDirOverride(localDir);
        std::cout << std::format("cache dir: {}\n", localDir);

        // --init-local exits before the main -ftime-trace wiring below, so init/write the
        // profiler here too. Captures the CoreCacheJsonBuild/Write scopes in SaveCoreBitcode.
        bool ft = args.hasFlag("ftime-trace");
        if (ft) llvm::timeTraceProfilerInitialize(500, "cflat");
        bool ok = LLVMBackend::RunInit(runtimeDir, args.hasFlag("verbose"));
        if (ft)
        {
            if (auto err = llvm::timeTraceProfilerWrite("init.time-trace.json", ""))
                llvm::consumeError(std::move(err));
            else
                std::cout << "Time trace written to init.time-trace.json\n";
            llvm::timeTraceProfilerCleanup();
        }
        if (ok && pruneLocal)
            ok = LLVMBackend::PruneCacheDir(localDir, runtimeDir, args.hasFlag("verbose"), "local");
        return ok ? 0 : 1;
    }

    const bool pruneUser = args.hasFlag("init-prune");
    if (args.hasFlag("init") || pruneUser)
    {
        std::cout << std::format("cache dir: {}\n", LLVMBackend::GetCflatCacheDir());

        // --init exits before the main -ftime-trace wiring below, so init/write the
        // profiler here too. Captures the CoreCacheJsonBuild/Write scopes in SaveCoreBitcode.
        bool ft = args.hasFlag("ftime-trace");
        if (ft) llvm::timeTraceProfilerInitialize(500, "cflat");
        bool ok = LLVMBackend::RunInit(runtimeDir, args.hasFlag("verbose"));
        if (ft)
        {
            if (auto err = llvm::timeTraceProfilerWrite("init.time-trace.json", ""))
                llvm::consumeError(std::move(err));
            else
                std::cout << "Time trace written to init.time-trace.json\n";
            llvm::timeTraceProfilerCleanup();
        }
        if (ok && pruneUser)
            ok = LLVMBackend::PruneCacheDir(LLVMBackend::GetCflatCacheDir(), runtimeDir,
                                            args.hasFlag("verbose"), "resolved");
        return ok ? 0 : 1;
    }

    if (args.hasFlag("print-supported-cpus"))
        return LLVMBackend::PrintSupportedCpus(
            args.getOption("platform").value_or(LLVMBackend::DefaultPlatform())) ? 0 : 1;

    if (args.hasFlag("print-host-cpu"))
        return LLVMBackend::PrintHostCpu() ? 0 : 1;

    // --winmd-sig-selftest: validate the parameterized-type signature encoder + PIID derivation
    // against published reference IIDs. Self-contained; no input file needed.
    if (args.hasFlag("winmd-sig-selftest"))
    {
        std::string report;
        bool ok = cflat_winmd::WinmdSignatureSelfTest(report);
        std::cout << report;
        return ok ? 0 : 1;
    }

    // --dump-winmd: read a .winmd into the projection model and print it (Phase 0 validation
    // of the WinrtModel + reader). Handled before the input-file check; it is self-contained.
    if (auto winmd = args.getOption("dump-winmd"))
    {
        cflat_winmd::Model model;
        std::string err;
        if (!cflat_winmd::ReadWinmd(*winmd, model, err))
        {
            std::cout << "Error: " << err << "\n";
            return 1;
        }
        std::cout << cflat_winmd::DumpModel(model);
        return 0;
    }

    // --winmd-instantiate: import a .winmd and instantiate well-known parameterized interfaces,
    // checking each derived PIID + vtable shape (M2 acceptance). Self-contained.
    if (auto winmd = args.getOption("winmd-instantiate"))
    {
        LLVMBackend compiler;
        compiler.SetRuntimeDir(runtimeDir);
        compiler.SetVerbose(args.hasFlag("verbose"));
        compiler.SetLocale(diagnosticLocale);
        compiler.SetLocaleDirectory(diagnosticLocaleDir);
        compiler.LoadLocale(args.hasFlag("verbose"));
        std::string report;
        bool ok = compiler.WinmdInstantiateSelfTest(*winmd, report);
        std::cout << report;
        return ok ? 0 : 1;
    }

    // --symbol: IDE-style quick symbol lookup. Handled before the "input file required"
    // check because it falls back to indexing the whole core library when no file is given.
    if (!args.getMultiOption("symbol").empty())
        return RunSymbolQuery(args, runtimeDir, !args.hasFlag("nologo"));
    if (!args.getMultiOption("symbol-dump").empty())
        return RunSymbolDumpQuery(args, runtimeDir, !args.hasFlag("nologo"));
    if (!args.getMultiOption("symbol-dump-ir").empty()
        || !args.getMultiOption("symbol-dump-opt").empty())
        return RunSymbolDumpIrQuery(args, runtimeDir);

    auto filename = args.getPositional(0);
    if (!filename)
    {
        std::cout << "Error: no input file specified.\n\n";
        args.printUsage();
        return 1;
    }

    // No banner and no "Done." - the version prints only for --version. --nologo still
    // silences the progress/summary lines below (scripts parse those logs).
    bool showProgress = !args.hasFlag("nologo");

    // -ftime-trace is a top-level switch: initialize the profiler up front so every
    // code path below (single compile or --check batch) is captured, and write the trace
    // at the matching exit. The TimeTraceScope annotations inside Compile feed it.
    bool ftimeTrace = args.hasFlag("ftime-trace");
    if (ftimeTrace)
    {
        // CFLAT_TIME_TRACE_GRANULARITY_US: drop scopes shorter than this (default 500 us).
        unsigned granularityUs = 500;
        if (const char* g = std::getenv("CFLAT_TIME_TRACE_GRANULARITY_US"); g && *g)
            granularityUs = static_cast<unsigned>(std::strtoul(g, nullptr, 10));
        llvm::timeTraceProfilerInitialize(granularityUs, "cflat");
    }
    auto writeTimeTrace = [&](const std::string& tracePath)
    {
        if (!ftimeTrace) return;
        if (auto err = llvm::timeTraceProfilerWrite(tracePath, ""))
            llvm::consumeError(std::move(err));
        else if (showProgress)
            std::cout << std::format("Time trace written to {}\n", tracePath);
        llvm::timeTraceProfilerCleanup();
    };

    // --grammar: parse each positional source file in isolation to validate its syntax,
    // emitting no output and pulling in no imports/core libraries. With -v, the full
    // parse-tree rule stack is printed for each file. A failing file does not abort the
    // batch; the exit code is non-zero if any file failed to parse.
    if (args.hasFlag("grammar"))
    {
        LLVMBackend compiler;
        compiler.SetRuntimeDir(runtimeDir);
        compiler.SetVerbose(args.hasFlag("verbose"));
        compiler.SetLocale(diagnosticLocale);
        compiler.SetLocaleDirectory(diagnosticLocaleDir);
        compiler.LoadLocale(args.hasFlag("verbose"));

        int failures = 0;
        for (size_t i = 0; i < args.positionalCount(); ++i)
        {
            if (!compiler.CheckGrammar(*args.getPositional(i)))
                ++failures;
        }
        if (showProgress)
            std::cout << std::format("Checked grammar of {} file(s), {} failed.\n",
                                     args.positionalCount(), failures);
        return failures == 0 ? 0 : 1;
    }

    // --check: compile every positional source file for diagnostics only, emitting no
    // output (used by test.bat to batch the err_*.cb negative tests). A single backend is
    // reused across files - ResetForReanalysis clears per-file state between them while the
    // core-library parse cache persists, so runtime.cb and its transitive imports are
    // parsed once for the whole batch. A failing file does not abort the batch; the overall
    // exit code is non-zero if any file failed.
    if (args.hasFlag("check"))
    {
        LLVMBackend compiler;
        compiler.SetRuntimeDir(runtimeDir);
        compiler.SetVerbose(args.hasFlag("verbose"));
        compiler.SetLocale(diagnosticLocale);
        compiler.SetLocaleDirectory(diagnosticLocaleDir);
        compiler.LoadLocale(args.hasFlag("verbose"));
        compiler.SetLocaleTemplateCollection(updateLocale.has_value());
        compiler.SetSkipRuntimeImport(args.hasFlag("no-runtime"));
        auto isolatedPolicy = ConfigureIsolatedMode(compiler, args);
        compiler.SetBatchMode(true);
        compiler.SetNoCache(args.hasFlag("no-cache") || isolatedPolicy.has_value());
        compiler.SetCppStrictNoexcept(args.hasFlag("cpp-strict-noexcept"));
        try
        {
            if (!compiler.SetCppStandard(args.getOption("cpp-std").value_or("c++20"))) return 1;
        }
        catch (const CompilerAbortException&) { return 1; }

        int failures = 0;
        for (size_t i = 0; i < args.positionalCount(); ++i)
        {
            std::string file = *args.getPositional(i);
            if (i > 0)
            {
                compiler.ResetForReanalysis();  // clear per-file state; keep the core parse cache
                if (isolatedPolicy) compiler.SetIsolatedPolicy(*isolatedPolicy);
            }
            compiler.SetLastFileOfBatch(i + 1 == args.positionalCount());
            bool fileOk = false;
            try
            {
                // A .winmd is WinRT metadata, not CFlat source: verify it parses into the
                // projection model (parse-only, no registration) instead of compiling it.
                bool isWinmd = file.size() >= 6 &&
                    _stricmp(file.c_str() + file.size() - 6, ".winmd") == 0;
                fileOk = isWinmd ? compiler.CheckWinmd(file) : compiler.Compile(args, file);
            }
            catch (const CompilerAbortException&) { fileOk = false; }
            catch (const ExpectedErrorReceived&)  { fileOk = false; }
            if (fileOk)
            {
                if (showProgress) std::cout << std::format("PASS: {}\n", file);
            }
            else
            {
                std::cout << std::format("FAIL: {}\n", file);
                ++failures;
            }
        }
        if (showProgress)
            std::cout << std::format("Checked {} file(s), {} failed.\n", args.positionalCount(), failures);

        if (updateLocale && !compiler.WriteCollectedLocale(*updateLocale, args.hasFlag("verbose")))
            return 1;

        if (!args.hasFlag("no-cache") && !isolatedPolicy) PredictionTables::Learn();
        if (ftimeTrace) compiler.JoinCHeaderDiskCacheWriters();
        writeTimeTrace("check.time-trace.json");
        return failures == 0 ? 0 : 1;
    }

    // Setup for the single compile, repeatable: a C++ demand-companion miss retries once.
    auto configureCompiler = [&](LLVMBackend& compiler) -> int
    {
        compiler.SetRuntimeDir(runtimeDir);
        compiler.SetVerbose(args.hasFlag("verbose"));
        compiler.SetLocale(diagnosticLocale);
        compiler.SetLocaleDirectory(diagnosticLocaleDir);
        compiler.LoadLocale(args.hasFlag("verbose"));
        compiler.SetLocaleTemplateCollection(updateLocale.has_value());
        compiler.SetSkipRuntimeImport(args.hasFlag("no-runtime"));
        auto isolatedPolicy = ConfigureIsolatedMode(compiler, args);
        compiler.SetNoCache(args.hasFlag("no-cache") || isolatedPolicy.has_value());
        compiler.SetCppStrictNoexcept(args.hasFlag("cpp-strict-noexcept"));
        if (!compiler.SetCppStandard(args.getOption("cpp-std").value_or("c++20"))) return 1;
        if (auto sub = args.getOption("subsystem"))
        {
            if (*sub != "console" && *sub != "windows")
            {
                std::cout << "Error: --subsystem must be 'console' or 'windows' (got '" << *sub << "').\n";
                return 1;
            }
            compiler.SetWindowsSubsystem(*sub);
        }
        compiler.SetAsan(args.hasFlag("asan"));
        compiler.SetSanitizeOwnership(args.hasFlag("sanitize-ownership"));

        bool heapAudit = args.hasFlag("heap-audit");
        if (heapAudit && !args.getOption("output"))
        {
            std::cout << "Error: --heap-audit requires -o; it links a C diagnostic object that the "
                         "HeapAudit oracle needs (it cannot run with --run or IR-only output).\n";
            return 1;
        }
        compiler.SetHeapAudit(heapAudit);

        bool runMode = args.hasFlag("run");
        if (runMode && (args.getOption("output") || args.getOption("out-lli")
                        || args.getOption("out-asm") || args.getOption("bitcode")))
        {
            std::cout << "Error: --run is read-only and writes nothing to disk; it cannot be combined "
                         "with -o, -l/--out-lli, --out-asm, or -b/--bitcode.\n";
            return 1;
        }
        // Program arguments after a bare "--" are only meaningful when JIT-executing with --run;
        // in any other mode they would silently go nowhere, so reject them up front.
        if (!args.passthrough().empty() && !runMode)
        {
            std::cout << "Error: program arguments after '--' are only valid with --run.\n";
            return 1;
        }
        compiler.SetRunMode(runMode);
        compiler.SetRunArgs(args.passthrough());

        return -1;
    };
    std::unordered_set<std::string> scannedForHeaders;
    for (size_t i = 0; i < args.positionalCount(); ++i)
        if (std::filesystem::path(*args.getPositional(i)).extension() == ".cb"
            && SourceImportsHeader(*args.getPositional(i), args.getMultiOption("import-dir"), scannedForHeaders))
        {
            PrefetchMacSdkPath();
            break;
        }
    if (args.getOption("output")) PrefetchClangResourceDir();
    auto compilerHolder = std::make_unique<LLVMBackend>();
    if (int rc = configureCompiler(*compilerHolder); rc >= 0) return rc;
    bool ok = compilerHolder->Compile(args);
    if (!ok && compilerHolder->CxxDemandRetryRequested())
    {
        /*
         * The first attempt already printed everything the program's analysis reports (it
         * failed only at the C++ companion link step), so the cold retry runs with stdout and
         * stderr captured up to its companions: shown only if the retry fails before them. The
         * time trace restarts so it describes the compile that produced the output.
         */
        std::unordered_map<std::string, int> alreadyShown;
        for (const std::string& line : compilerHolder->PrintedDiagnostics()) ++alreadyShown[line];
        compilerHolder = std::make_unique<LLVMBackend>();
        if (int rc = configureCompiler(*compilerHolder); rc >= 0) return rc;
        compilerHolder->SetCxxDemandCacheBypass(true);
        if (ftimeTrace)
        {
            llvm::timeTraceProfilerCleanup();
            llvm::timeTraceProfilerInitialize(500, "cflat");
        }
        std::cout.flush();
        llvm::outs().flush();
        std::fflush(stdout);
        std::fflush(stderr);
        std::FILE* capture = std::tmpfile();
        const int savedOut = capture != nullptr ? CFLAT_DUP(1) : -1;
        const int savedErr = capture != nullptr ? CFLAT_DUP(2) : -1;
        const bool captured = savedOut >= 0 && savedErr >= 0
            && CFLAT_DUP2(CFLAT_FILENO(capture), 1) >= 0
            && CFLAT_DUP2(CFLAT_FILENO(capture), 2) >= 0;
        bool resumed = false;
        auto resume = [&]() {
            if (!captured || resumed) return;
            resumed = true;
            std::cout.flush();
            llvm::outs().flush();
            std::fflush(stdout);
            std::fflush(stderr);
            CFLAT_DUP2(savedOut, 1);
            CFLAT_DUP2(savedErr, 2);
        };
        // Shows the retry's captured output minus the diagnostics the first attempt printed.
        auto showCaptured = [&]() {
            if (!captured || resumed) return;
            resume();
            std::rewind(capture);
            std::string text;
            char buffer[4096];
            size_t n = 0;
            while ((n = std::fread(buffer, 1, sizeof(buffer), capture)) > 0) text.append(buffer, n);
            for (size_t pos = 0; pos < text.size();)
            {
                size_t end = text.find('\n', pos);
                if (end == std::string::npos) end = text.size();
                auto shown = alreadyShown.find(text.substr(pos, end - pos));
                if (shown != alreadyShown.end() && shown->second > 0) --shown->second;
                else std::fwrite(text.data() + pos, 1, std::min(end + 1, text.size()) - pos, stdout);
                pos = end + 1;
            }
            std::fflush(stdout);
        };
        // Past the companions the retry reports new things (linking), so show them live.
        compilerHolder->SetCxxDemandRetryResume(resume);
        // An error the cached attempt did not hit exits before the companions: show it.
        compilerHolder->SetCxxDemandRetryFailure(showCaptured);
        ok = compilerHolder->Compile(args);
        compilerHolder->SetCxxDemandRetryResume(nullptr);
        compilerHolder->SetCxxDemandRetryFailure(nullptr);
        if (!ok) showCaptured();
        resume();
        if (savedOut >= 0) CFLAT_CLOSE(savedOut);
        if (savedErr >= 0) CFLAT_CLOSE(savedErr);
        if (capture != nullptr) std::fclose(capture);
    }
    LLVMBackend& compiler = *compilerHolder;

    if (updateLocale && !compiler.WriteCollectedLocale(*updateLocale, args.hasFlag("verbose")))
        return 1;

    if (ftimeTrace) compiler.JoinCHeaderDiskCacheWriters();
    writeTimeTrace(std::filesystem::path(*filename).stem().string() + ".time-trace.json");

    if (!ok)
    {
        std::cout << "Compilation failed.\n";
        return 1;
    }

    if (manifestEligible)
    {
        std::string effectiveOutput = *args.getOption("output");
#if defined(_WIN32)
        auto platform = args.getOption("platform").value_or("win64");
        if ((platform == "win32" || platform == "win64")
            && !std::filesystem::path(effectiveOutput).has_extension())
            effectiveOutput += ".exe";
#endif
        // The build already succeeded; a manifest that cannot be written only costs the
        // next run its up-to-date short-circuit, so it is reported and not treated as failure.
        if (!LLVMBackend::WriteDependencyManifest(effectiveOutput, args.normalizedArguments(),
                                                  compiler.GetDependencyFiles(),
                                                  compiler.GetEmbeddedAssets()))
            std::cout << std::format("note: could not write dependency manifest for '{}'; the next build will not be skipped.\n",
                                     effectiveOutput);
    }

    // --run: the process exit code is the JIT'd program's exit code, and the output is
    // exactly what the program itself printed.
    if (args.hasFlag("run"))
        return compiler.GetJitExitCode();

    // --emit-winmd: after a successful compile, write the [winrt] surface to a .winmd. The
    // assembly name is the output file stem (e.g. Zoo.winmd -> "Zoo").
    if (auto winmdOut = args.getOption("emit-winmd"))
    {
        std::string asmName = std::filesystem::path(*winmdOut).stem().string();
        if (!compiler.EmitWinmd(*winmdOut, asmName))
            return 1;
        if (showProgress)
            std::cout << std::format("Emitted {}\n", *winmdOut);
    }

    return 0;
}
