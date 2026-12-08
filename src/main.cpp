#include <iostream>
#include <string>
#include <cstdlib>
#include <cctype>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <exception>
#include "frontend/Lexer.h"
#include "frontend/Parser.h"
#include "memory/Value.h"
#include "memory/SipHash.h"
#include "vm/HelpRouter.h"
#include "utils/RuntimeInfo.h"
#include "frontend/Highlight.h"
#include "utils/fmt/Formatter.h"
#include "vm/BuiltinRegistry.h"
#include "vm/internal/PathUtils.h"
#include "compiler/Resolver.h"
#include "compiler/IRBuilder.h"
#include "compiler/IROptimizer.h"
#include "compiler/RegisterAllocator.h"
#include "compiler/Emitter.h"
#include "vm/VM.h"
#include "vm/BytecodeSerializer.h"
#include "utils/lsp/LspServer.h"
#include <csignal>
#include <atomic>
#include <thread>
#include <random>
#include <array>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace jc {
    std::atomic<bool> g_isWaitingForInput{ false };
    extern std::string g_workspacePath;
    extern std::string g_cwd();
}

// 信号处理
static std::atomic<int> g_sigintCount{ 0 };
static std::atomic<int> g_promptSigintCount{ 0 };
static std::atomic<bool> g_promptInterruptHandled{ false };
static std::atomic<bool> g_hardKillRequested{ false };
static auto g_lastSigintTime = std::chrono::steady_clock::now();

static void resetAnsiColors();
extern jc::VM vm;

// Runs on the VM/main thread after the interpreter has unwound. Never perform
// VM teardown or std::exit from the signal/console thread.
static void finishHardKill() {
    if (!g_hardKillRequested.exchange(false, std::memory_order_relaxed)) return;
    std::cerr << "\n[Hard Kill] Multiple Ctrl+C detected. Exiting immediately.\n";
    resetAnsiColors();
    vm.shutdown();
    std::exit(1);
}

// Last-resort watchdog. The normal path above unwinds and shuts down on the
// VM thread. If a native call cannot be interrupted, force process exit
// without running destructors while the VM is still alive.
static void startHardKillWatchdog() {
    std::thread([]() {
        bool armed = false;
        auto armedAt = std::chrono::steady_clock::now();
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            bool requested = g_hardKillRequested.load(std::memory_order_relaxed);
            if (!requested) {
                armed = false;
                continue;
            }
            if (!armed) {
                armed = true;
                armedAt = std::chrono::steady_clock::now();
                continue;
            }
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - armedAt).count() >= 1000) {
                std::_Exit(1);
            }
        }
    }).detach();
}

#ifdef _WIN32
static bool stdinIsConsole() {
    DWORD mode = 0;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    return in != INVALID_HANDLE_VALUE && GetConsoleMode(in, &mode) != 0;
}
#else
static bool stdinIsConsole() { return isatty(fileno(stdin)) != 0; }
#endif

// One physical Ctrl+C may surface either as SIGINT or as an EOF from
// getline. Count it once, require three distinct presses, and let the
// REPL consume the "already handled" marker on the EOF path.
static void notePromptInterrupt() {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastSigintTime).count();
    if (elapsed < 50) return; // duplicate delivery of the same keypress
    if (elapsed < 1000) g_promptSigintCount++;
    else g_promptSigintCount = 1;
    g_lastSigintTime = now;
    g_promptInterruptHandled.store(true, std::memory_order_relaxed);

    if (g_promptSigintCount >= 3) {
        extern bool g_quiet;
        if (!g_quiet) std::cout << "\nGoodbye!" << std::endl;
        resetAnsiColors();
        vm.shutdown();
        std::exit(0);
    }

    jc::g_interruptRequested.store(true, std::memory_order_relaxed);
}

void saveWorkspace(const std::string& filename, bool silent = false);

// ANSI colors are terminal state, not process state. Any exit path that
// bypasses normal output cleanup can leave the terminal colored.
// LSP uses stdout as a protocol pipe: never write color bytes there.
static bool g_suppressAnsiOutput = false;

static bool ansiOutputIsTerminal(FILE* stream
#ifdef _WIN32
                                 , DWORD stdHandle
#endif
) {
#ifdef _WIN32
    (void)stream;
    HANDLE h = GetStdHandle(stdHandle);
    if (h == INVALID_HANDLE_VALUE || h == nullptr) return false;
    DWORD mode = 0;
    return GetConsoleMode(h, &mode) != 0;
#else
    return stream && isatty(fileno(stream)) != 0;
#endif
}

static void resetAnsiColorsUnsafe() {
    if (g_suppressAnsiOutput) return;
    static const char reset[] = "\033[0m";
#ifdef _WIN32
    DWORD written = 0;
    if (ansiOutputIsTerminal(nullptr, STD_OUTPUT_HANDLE)) {
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), reset, 4, &written, nullptr);
    }
    if (ansiOutputIsTerminal(nullptr, STD_ERROR_HANDLE)) {
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), reset, 4, &written, nullptr);
    }
#else
    if (ansiOutputIsTerminal(stdout, 0)) {
        ssize_t ignored = ::write(STDOUT_FILENO, reset, 4);
        (void)ignored;
    }
    if (ansiOutputIsTerminal(stderr, 0)) {
        ssize_t ignored = ::write(STDERR_FILENO, reset, 4);
        (void)ignored;
    }
#endif
}

static void resetAnsiColors() {
    if (!jc::colorsEnabled || g_suppressAnsiOutput) return;
    std::cout.flush();
    std::cerr.flush();
    resetAnsiColorsUnsafe();
}

void sigintHandler(int signum) {
    (void)signum;
    std::signal(SIGINT, sigintHandler); // 重新注册，防止某些平台恢复默认处理

    if (jc::g_isWaitingForInput.load(std::memory_order_relaxed)) {
        notePromptInterrupt();
        return;
    }

    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastSigintTime).count() < 1000) {
        g_sigintCount++;
    }
    else {
        g_sigintCount = 1;
    }
    g_lastSigintTime = now;

    if (g_sigintCount >= 3) {
        // Do not touch the VM or call std::exit on the signal thread. The
        // interpreter notices g_interruptRequested and unwinds to main.
        g_hardKillRequested.store(true, std::memory_order_relaxed);
        jc::g_interruptRequested.store(true, std::memory_order_relaxed);
        return;
    }

    jc::g_interruptRequested.store(true, std::memory_order_relaxed);
}

// 延续字符串判定
static bool endsWithContinuation(const std::string& line) {
    size_t e = line.find_last_not_of(" \t\r\n");
    if (e == std::string::npos) return false;

    char c = line[e];
    if (c == '+' || c == '-' || c == '*' || c == '/' || c == '\\' ||
        c == '%' || c == '^' || c == ',' || c == '=' || c == '.' ||
        c == ':' || c == '?' || c == '|' || c == '&' || c == '<' ||
        c == '>' || c == '!') {
        return true;
    }

    auto endsWithWord = [&](const std::string& word) {
        if (e + 1 < word.length()) return false;
        size_t start = e + 1 - word.length();
        if (line.substr(start, word.length()) != word) return false;
        if (start > 0 && (std::isalnum(static_cast<unsigned char>(line[start - 1])) || line[start - 1] == '_')) return false;
        return true;
        };

    if (endsWithWord("in")) {
        return true;
    }

    return false;
}

std::string getExecutableDir() {
    namespace fs = std::filesystem;
#ifdef _WIN32
    wchar_t buf[2048];
    if (GetModuleFileNameW(nullptr, buf, 2048)) {
        return jc::from_path(fs::path(buf).parent_path());
    }
#endif
    return jc::from_path(fs::current_path());
}

void printHelp() {
    jc::HelpRouter::printMainHelp();
}

void printHelpTopic(const std::string& topic) {
    jc::HelpRouter::printHelpTopic(topic);
}

// 核心 VM 实例和全局上下文
jc::VM vm;
bool g_showDisasm = false;  // ★ 新增：字节码反汇编开关
bool g_disasmVerbose = false; // 反汇编：紧凑 / 语义展开
bool g_showIR = false;      // ★ 新增：IR 图打印开关
bool g_showHIR = false;     // ★ 新增：JIT HIR 图打印开关
bool g_showMachineCode = false; // ★ 新增：JIT 机器码打印开关
bool g_autoDebug = false;
bool g_profile = false;
bool g_quiet = false;
bool g_showNone = false;
bool g_silentRepl = false;
bool g_enableJit = false;

// ★ 消费编译器/VM 指令（行首 # 开头）。
static std::string trimDirectiveArg(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::vector<long long> parseVersionParts(const std::string& text) {
    std::vector<long long> parts;
    size_t start = 0;
    while (start <= text.size()) {
        size_t dot = text.find('.', start);
        std::string seg = text.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (seg.empty()) return {};
        for (char c : seg) if (!std::isdigit(static_cast<unsigned char>(c))) return {};
        try { parts.push_back(std::stoll(seg)); } catch (...) { return {}; }
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return parts;
}

static int compareVersions(const std::vector<long long>& a, const std::vector<long long>& b) {
    size_t n = std::max(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        long long av = i < a.size() ? a[i] : 0;
        long long bv = i < b.size() ? b[i] : 0;
        if (av < bv) return -1;
        if (av > bv) return 1;
    }
    return 0;
}

static void requireVersion(const std::string& rawArgs, const std::string& sourceFile) {
    std::string spec = trimDirectiveArg(rawArgs);
    std::string op = ">=";
    for (const char* candidate : {">=", "<=", "==", ">", "<", "="}) {
        size_t n = std::strlen(candidate);
        if (spec.compare(0, n, candidate) == 0) {
            op = candidate;
            spec = trimDirectiveArg(spec.substr(n));
            break;
        }
    }
    if (spec.empty()) {
        JC2_THROW(ParserError, "#version expects a version, e.g. #version >= 2.6.5.0.");
    }
    auto required = parseVersionParts(spec);
    auto current = parseVersionParts(jc::VERSION);
    if (required.empty() || current.empty()) {
        JC2_THROW(ParserError, "#version expects a numeric version, got '" + spec + "'.");
    }
    int cmp = compareVersions(current, required);
    bool ok = false;
    if (op == ">=") ok = cmp >= 0;
    else if (op == ">") ok = cmp > 0;
    else if (op == "==" || op == "=") ok = cmp == 0;
    else if (op == "<=") ok = cmp <= 0;
    else if (op == "<") ok = cmp < 0;
    if (!ok) {
        JC2_THROW(ParserError, "#version requires " + op + " " + spec +
                   "; running " + jc::VERSION + " (" + sourceFile + ").");
    }
}

static std::string directiveMessage(const std::string& raw) {
    std::string text = trimDirectiveArg(raw);
    if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') ||
                             (text.front() == '\'' && text.back() == '\''))) {
        text = text.substr(1, text.size() - 2);
    }
    return text;
}

static std::string currentPlatformName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

static void processDirectives(const std::vector<jc::Directive>& directives, const std::string& sourceFile) {
    for (const auto& d : directives) {
        if (d.name == "!") continue;  // Shebang，no-op
        if (d.name == "version") {
            requireVersion(d.args, sourceFile);
            continue;
        }
        if (d.name == "platform") {
            std::string required = trimDirectiveArg(d.args);
            if (required != "windows" && required != "linux" && required != "macos") {
                JC2_THROW(ParserError, "#platform expects windows, linux, or macos, got '" + required + "'.");
            }
            std::string current = currentPlatformName();
            if (required != current) {
                JC2_THROW(ParserError, "#platform requires " + required + "; running " + current +
                           " (" + sourceFile + ":" + std::to_string(d.line) + ")");
            }
            continue;
        }
        if (d.name == "warning") {
            std::string msg = directiveMessage(d.args);
            std::cerr << sourceFile << ":" << d.line << ": warning: " << msg << "\n";
            continue;
        }
        if (d.name == "error") {
            std::string msg = directiveMessage(d.args);
            JC2_THROW(ParserError, "#error: " + msg + " (" + sourceFile + ":" + std::to_string(d.line) + ")");
        }
        JC2_THROW(ParserError, "Unknown directive '#" + d.name + "'.");
    }
}

// ★ 执行一段任意多行/单行代码的统一接口
jc::Value evalCode(const std::string& code, const std::string& sourceFile, bool isFile = false) {
    auto profileCompileStart = std::chrono::steady_clock::now();
    jc::Lexer lexer(code, sourceFile);                       // ★
    auto tokens = lexer.tokenize();
    processDirectives(lexer.directives, sourceFile);
    jc::Parser parser(tokens, sourceFile);                   // ★
    auto ast = parser.parse();

    auto& fns = vm.getCompiledFunctions();
    size_t currentFnsSize = fns.size();

    jc::Resolver resolver;
    resolver.setKnownConstGlobals(&vm.getConstGlobals());
    resolver.resolve(ast.get());

    jc::IRGraph graph;
    jc::IRBuilder builder(&graph, &fns, nullptr, nullptr, &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
    builder.build(ast.get());

    if (g_showIR) graph.print(isFile ? "Script Unoptimized" : "REPL Unoptimized");

    jc::IROptimizer::optimize(&graph);
    if (g_showIR) graph.print(isFile ? "Script Optimized" : "REPL Optimized");

    jc::RegisterAllocator::allocate(&graph);
    if (g_showIR) graph.print(isFile ? "Script Allocated" : "REPL Allocated");

    jc::Chunk chunk;
    int localCount = jc::Emitter::emit(&graph, chunk);
    if (g_profile) {
        vm.profileAddParseCompile(
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - profileCompileStart).count());
    }

    if (g_showDisasm) {
        for (size_t i = currentFnsSize; i < fns.size(); ++i) {
            std::string chunkName = fns[i]->name;
            chunkName = "Function: " + chunkName;
            fns[i]->chunk.disassemble(chunkName, g_disasmVerbose);
        }
        chunk.disassemble(isFile ? "Script Chunk" : "REPL Chunk", g_disasmVerbose);
    }

    size_t includeDepth = vm.includeStackDepth();
    try {
        return vm.execute(chunk, localCount, sourceFile);
    } catch (...) {
        vm.restoreTransientState(includeDepth);
        throw;
    }
}

// Display paths (eval result and interactive REPL) must use the language str
// operation so native and script dunders share the RenderOperation state machine.
std::string renderForDisplay(const jc::Value& result) {
    if (result.isNone()) return "";
    vm.setGlobal("ANS", result);
    jc::Value rendered = evalCode("str(ANS)", "<display>", false);
    if (rendered.isString()) return rendered.asString();
    return rendered.toString();
}

void runScript(const std::string& filepath, bool isImport = false) {
    std::string resolvedPath = jc::helpers::safeResolvePath(filepath);
    if (!std::filesystem::exists(jc::to_path(resolvedPath))) {
        std::string jcbPath = jc::helpers::safeResolvePath(filepath + ".jcb");
        if (std::filesystem::exists(jc::to_path(jcbPath))) {
            resolvedPath = jcbPath;
        } else {
            resolvedPath = jc::helpers::safeResolvePath(filepath + ".jc2");
        }
    }
    if (!std::filesystem::exists(jc::to_path(resolvedPath))) {
        std::cerr << "IO Error: Cannot open script '" << filepath << "'." << std::endl;
        return;
    }

    std::string ext = jc::from_path(jc::to_path(resolvedPath).extension());
    if (ext == ".jcb") {
        bool fallbackToSource = false;
        jc::helpers::g_scriptDirStack.push_back(jc::from_path(jc::to_path(resolvedPath).parent_path()));
        try {
            auto modFn = jc::BytecodeSerializer::loadJCB(resolvedPath, &vm);
            int fnIdx = static_cast<int>(vm.getCompiledFunctions().size()) - 1;
            jc::Value result = vm.callVMFunction(fnIdx, {});
            if (!result.isNone()) {
                vm.setGlobal("ANS", result);
            }
        } catch (const jc::EngineInterruptError&) {
            finishHardKill();
            if (isImport) throw;
            std::cerr << "\n^C KeyboardInterrupt in script '" << resolvedPath << "'" << std::endl;
        } catch (const jc::Jc2Error& ex) {
            if (ex.errorClass == jc::err::IOErrorClass && (ex.message == "MAGIC_MISMATCH" || ex.message == "VERSION_MISMATCH")) {
                fallbackToSource = true;
            } else {
                if (isImport) throw;
                std::cerr << "\n" << jc::col(jc::Ansi::BRIGHT_RED)
                    << "In '" << resolvedPath << "':\n"
                    << ex.what() << std::endl;
            }
        } catch (const std::exception& ex) {
            if (isImport) throw;
            std::cerr << "\n" << jc::col(jc::Ansi::BRIGHT_RED)
                << "In '" << resolvedPath << "':\n"
                << ex.what() << std::endl;
        }
        jc::helpers::g_scriptDirStack.pop_back();

        if (fallbackToSource) {
            std::string jc2Path = jc::from_path(jc::to_path(resolvedPath).replace_extension(".jc2"));
            if (std::filesystem::exists(jc::to_path(jc2Path))) {
                resolvedPath = jc2Path;
            } else {
                std::cerr << "   VM Error: Bytecode version mismatch and source file not found for '" << resolvedPath << "'." << std::endl;
                return;
            }
        } else {
            return;
        }
    }

    std::ifstream file(jc::to_path(resolvedPath));
    if (!file.is_open()) {
        std::cerr << "IO Error: Cannot open script '" << filepath << "'." << std::endl;
        return;
    }

    // ★ 一次性读取整个文件
    std::string code, line;
    while (std::getline(file, line)) code += line + "\n";
    file.close();

    jc::helpers::g_scriptDirStack.push_back(
        jc::from_path(jc::to_path(resolvedPath).parent_path()));

    try {
        // ★ 将 resolvedPath 传进虚拟机
        jc::Value result = evalCode(code, resolvedPath, true);
        if (!result.isNone()) {
            vm.setGlobal("ANS", result);
        }
    }
    catch (const jc::EngineInterruptError&) {
        finishHardKill();
        if (isImport) throw;
        std::cerr << "\n^C KeyboardInterrupt in script '" << resolvedPath << "'" << std::endl;
    }
    catch (const std::exception& ex) {
        if (isImport) throw;
        // 注意这里不在最后加 RESET，交给底层传递回来的字符串本身控制
        std::cerr << "\n" << jc::col(jc::Ansi::BRIGHT_RED)
            << "In '" << resolvedPath << "':\n"
            << ex.what() << std::endl;
    }

    jc::helpers::g_scriptDirStack.pop_back();
}

std::string getWorkspaceDir() {
    if (jc::g_workspacePath.empty()) {
        auto u8str = std::filesystem::current_path().u8string();
        return std::string(u8str.begin(), u8str.end());
    }
    return jc::g_workspacePath;
}

void saveWorkspace(const std::string& filename, bool silent) {
    namespace fs = std::filesystem;

    std::string wp = getWorkspaceDir();

    fs::path dir = jc::to_path(wp);
    if (!fs::exists(dir)) fs::create_directories(dir);
    std::string path = jc::from_path(dir / jc::to_path(filename + ".jcw"));

    try {
        jc::BytecodeSerializer::saveJCW(path, &vm);
        if (!silent) std::cout << "Saved workspace snapshot to " << path << std::endl;
    } catch (const std::exception& e) {
        if (!silent) std::cerr << "Failed to save workspace: " << e.what() << std::endl;
    }
}

void listWorkspaces() {
    namespace fs = std::filesystem;
    std::string wp = getWorkspaceDir();
    fs::path dir = jc::to_path(wp);

    if (!fs::exists(dir)) {
        std::cout << "No workspaces found.\n";
        return;
    }

    std::cout << "Available workspaces:\n";
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".jcw") {
            std::cout << "  - " << jc::from_path(entry.path().stem()) << "\n";
            count++;
        }
    }
    if (count == 0) std::cout << "  (none)\n";
}

void loadWorkspace(const std::string& arg, bool silent = false, bool merge = false, bool infoOnly = false) {
    namespace fs = std::filesystem;
    fs::path targetPath;
    bool isExplicitPath = false;

    if (arg.find('/') != std::string::npos || arg.find('\\') != std::string::npos || (arg.length() >= 4 && arg.substr(arg.length() - 4) == ".jcw")) {
        isExplicitPath = true;
        targetPath = jc::to_path(arg);
        if (!targetPath.is_absolute()) {
            targetPath = jc::to_path(jc::g_cwd()) / targetPath;
        }
        if (targetPath.extension() != ".jcw") {
            targetPath += ".jcw";
        }
    } else {
        std::string wp = getWorkspaceDir();
        targetPath = jc::to_path(wp) / jc::to_path(arg + ".jcw");
    }

    if (!fs::exists(targetPath)) {
        if (!silent) std::cerr << "IO Error: Workspace not found at " << jc::from_path(targetPath) << ".\n";
        return;
    }

    try {
        jc::BytecodeSerializer::loadJCW(jc::from_path(targetPath), &vm, merge, infoOnly);
        if (infoOnly) return;
        if (!silent) {
            if (merge) std::cout << "Workspace merged from " << jc::from_path(targetPath) << std::endl;
            else std::cout << "Workspace loaded from " << jc::from_path(targetPath) << std::endl;
        }

        if (isExplicitPath) {
            auto u8str = fs::weakly_canonical(targetPath.parent_path()).u8string();
            jc::g_workspacePath = std::string(u8str.begin(), u8str.end());
            if (!silent) std::cout << "Workspace directory changed to " << jc::g_workspacePath << std::endl;
        }
    } catch (const std::exception& e) {
        if (!silent) std::cerr << "Failed to load workspace: " << e.what() << std::endl;
    }
}

void deleteWorkspace(const std::string& arg, bool silent = false) {
    namespace fs = std::filesystem;
    fs::path targetPath;

    if (arg.find('/') != std::string::npos || arg.find('\\') != std::string::npos || (arg.length() >= 4 && arg.substr(arg.length() - 4) == ".jcw")) {
        targetPath = jc::to_path(arg);
        if (!targetPath.is_absolute()) {
            targetPath = jc::to_path(jc::g_cwd()) / targetPath;
        }
        if (targetPath.extension() != ".jcw") {
            targetPath += ".jcw";
        }
    } else {
        std::string wp = getWorkspaceDir();
        targetPath = jc::to_path(wp) / jc::to_path(arg + ".jcw");
    }

    if (!fs::exists(targetPath)) {
        if (!silent) std::cerr << "IO Error: Workspace not found at " << jc::from_path(targetPath) << ".\n";
        return;
    }

    try {
        fs::remove(targetPath);
        if (!silent) std::cout << "Workspace deleted: " << jc::from_path(targetPath) << std::endl;
    } catch (const std::exception& e) {
        if (!silent) std::cerr << "Failed to delete workspace: " << e.what() << std::endl;
    }
}

int runTestSuite(const std::string& testPath, const std::string& exeDir) {
    namespace fs = std::filesystem;
    // 默认目录必须与 CMakeLists 的同步目标一致：测试被复制到
    // <exe 旁>/test/tests（见 CMakeLists.txt 的 SYNC_CMD_TESTS 与 install 规则），
    // 早前这里写成 <exe 旁>/tests（少一层 test/），导致 `jc2 test` 直接报目录不存在。
    fs::path targetPath = testPath.empty() ? jc::to_path(exeDir) / "test" / "tests" : jc::to_path(testPath);

    if (!fs::exists(targetPath) || !fs::is_directory(targetPath)) {
        std::cerr << jc::col(jc::Ansi::BRIGHT_RED) << "Test Error: Directory not found -> " << jc::from_path(targetPath) << jc::col(jc::Ansi::RESET) << std::endl;
        return 1;
    }

    std::cout << jc::col(jc::Ansi::BRIGHT_CYAN) << "=========================================\n"
              << "JC2 Test Suite Started\n"
              << "Target: " << jc::from_path(targetPath) << "\n"
              << "=========================================\n" << jc::col(jc::Ansi::RESET);

    int total = 0;
    int passed = 0;
    int failed = 0;
    std::vector<std::string> failedFiles;

    // 收集所有测试文件以保证顺序稳定
    std::vector<fs::path> testFiles;
    for (const auto& entry : fs::recursive_directory_iterator(targetPath)) {
        if (entry.is_regular_file() && jc::from_path(entry.path().extension()) == ".jc2") {
            testFiles.push_back(entry.path());
        }
    }
    std::sort(testFiles.begin(), testFiles.end());

    for (const auto& path : testFiles) {
        total++;
        std::string filepath = jc::from_path(path);
        std::string filename = jc::from_path(path.filename());

        // Reset Environment
        vm.clearGlobals();
        vm.setGlobal("ANS", jc::Value::none());
        jc::helpers::g_scriptDirStack.clear();

        std::cout << jc::col(jc::Ansi::BRIGHT_BLUE) << "\n[TEST] Running " << filename << "..." << jc::col(jc::Ansi::RESET) << std::endl;

        std::ifstream file(path);
        if (!file.is_open()) {
            std::cout << jc::col(jc::Ansi::BRIGHT_RED) << "  -> [FAIL] (IO Error)" << jc::col(jc::Ansi::RESET) << std::endl;
            failed++;
            failedFiles.push_back(filename + " (IO Error)");
            continue;
        }

        std::string code, line;
        while (std::getline(file, line)) code += line + "\n";
        file.close();

        jc::helpers::g_scriptDirStack.push_back(jc::from_path(path.parent_path()));

        try {
            evalCode(code, filepath, true);
            std::cout << jc::col(jc::Ansi::BRIGHT_GREEN) << "  -> [PASS] " << filename << jc::col(jc::Ansi::RESET) << std::endl;
            passed++;
        } catch (const std::exception& ex) {
            std::cout << jc::col(jc::Ansi::BRIGHT_RED) << "  -> [FAIL] " << filename << jc::col(jc::Ansi::RESET) << std::endl;
            std::cerr << "     Error: " << ex.what() << std::endl;
            failed++;
            failedFiles.push_back(filename);
        } catch (...) {
            std::cout << jc::col(jc::Ansi::BRIGHT_RED) << "  -> [FAIL] " << filename << jc::col(jc::Ansi::RESET) << std::endl;
            std::cerr << "     Error: Unknown Exception" << std::endl;
            failed++;
            failedFiles.push_back(filename);
        }
        jc::helpers::g_scriptDirStack.clear();
    }

    std::cout << jc::col(jc::Ansi::BRIGHT_CYAN) << "\n=========================================\n"
              << "JC2 Test Suite Summary\n"
              << "=========================================\n" << jc::col(jc::Ansi::RESET);
    std::cout << "Total Tests : " << total << "\n";
    std::cout << jc::col(jc::Ansi::BRIGHT_GREEN) << "Passed      : " << passed << jc::col(jc::Ansi::RESET) << "\n";
    if (failed > 0) {
        std::cout << jc::col(jc::Ansi::BRIGHT_RED) << "Failed      : " << failed << jc::col(jc::Ansi::RESET) << "\n\n";
        std::cout << "Failed Tests:\n";
        for (const auto& f : failedFiles) {
            std::cout << "  - " << f << "\n";
        }
    } else {
        std::cout << jc::col(jc::Ansi::BRIGHT_GREEN) << "\nAll tests passed successfully! 🎉" << jc::col(jc::Ansi::RESET) << "\n";
    }
    std::cout << jc::col(jc::Ansi::BRIGHT_CYAN) << "=========================================\n" << jc::col(jc::Ansi::RESET);

    return failed > 0 ? 1 : 0;
}

#ifdef _WIN32
// MSVC main() receives argv in the ANSI code page. All path handling in JC2
// expects UTF-8, so normalize once before parsing the command line.
static void normalizeUtf8Argv(int& argc, char**& argv,
                              std::vector<std::string>& storage,
                              std::vector<char*>& ptrs) {
    if (argc <= 0 || !argv) return;
    std::vector<std::string> converted;
    converted.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        int wlen = MultiByteToWideChar(CP_ACP, 0, argv[i], -1, nullptr, 0);
        if (wlen <= 0) return;
        std::wstring wide(static_cast<size_t>(wlen), L'\0');
        if (MultiByteToWideChar(CP_ACP, 0, argv[i], -1, wide.data(), wlen) <= 0) return;
        int u8len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (u8len <= 0) return;
        std::string utf8(static_cast<size_t>(u8len), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, utf8.data(), u8len, nullptr, nullptr) <= 0) return;
        utf8.resize(static_cast<size_t>(u8len - 1));
        converted.push_back(std::move(utf8));
    }
    storage = std::move(converted);
    ptrs.clear();
    ptrs.reserve(storage.size());
    for (auto& s : storage) ptrs.push_back(s.data());
    argc = static_cast<int>(ptrs.size());
    argv = ptrs.data();
}
#endif

int main(int argc, char* argv[]) {
#ifdef _WIN32
    std::vector<std::string> utf8Storage;
    std::vector<char*> utf8Ptrs;
    normalizeUtf8Argv(argc, argv, utf8Storage, utf8Ptrs);
    // Set the console code pages directly. Spawning `cmd /c chcp 65001`
    // added a full child process (~20-35 ms) to every startup.
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
#endif
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string(argv[i]) == "lsp") {
            g_suppressAnsiOutput = true;
            jc::colorsEnabled = false;
            break;
        }
    }
    jc::initSipHashSeed();
    jc::enableAnsiColors();
    resetAnsiColorsUnsafe(); // clear color left by a previous abnormal exit
    std::atexit([]() { resetAnsiColors(); });
    std::set_terminate([]() { resetAnsiColorsUnsafe(); std::abort(); });
#ifdef _WIN32
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS*) -> LONG {
        resetAnsiColorsUnsafe();
        return EXCEPTION_CONTINUE_SEARCH;
    });
#endif
    std::signal(SIGINT, sigintHandler);
    startHardKillWatchdog();
    std::string exeDir = getExecutableDir();
    // ===== 初始化超级虚拟机 =====
    jc::VM::activeVM = &vm;
    jc::BuiltinRegistry registry;
    registry.registerAll();
    for (const auto& [name, fn] : registry.getBuiltins()) {
        const auto& paramNames = registry.getParamNames().find(name)->second;
        const auto& restName = registry.getRestName().find(name)->second;
        const auto& kwargNames = registry.getKwargNames().find(name)->second;
        const auto& kwargsName = registry.getKwargsName().find(name)->second;
        int kwargDefaultCount = registry.getKwargDefaultCount().find(name)->second;
        const auto& kwargDefaultValueTexts = registry.getKwargDefaultValueTexts().find(name)->second;
        const auto& paramTypes = registry.getParamTypes().find(name)->second;
        const auto& returnType = registry.getReturnType().find(name)->second;
        int defaultCount = registry.getDefaultCount().find(name)->second;
        vm.registerBuiltin(name, fn, paramNames, restName, kwargNames, kwargsName, kwargDefaultCount, kwargDefaultValueTexts, paramTypes, returnType, defaultCount);
        // ★ 我们把内置方法只留给原生表处理！彻底释放 Globals 字典空间供用户自由重载调用！
    }

    // 初始化系统常量
    // ★ 数学常量（PI/E/i/I）已移入 math 命名空间（math.PI / math.E / math.i / math.I），
    //   不再注入裸全局名：`i` 常被用作循环变量，顶层 `for (i in ...)` 会静默覆写虚数单位。
    vm.setGlobal("ANS", jc::Value::none());

    // 绑定虚拟机外包服务给系统级运行时回调！
    jc::helpers::setGlobalCallback = [](const std::string& name, const jc::Value& val) {
        vm.setGlobal(name, val);
    };
    jc::helpers::evalCallback = [](const std::string& code) -> jc::Value { return evalCode(code, "<eval>", false); };
    jc::helpers::runFileCallback = [](const std::string& path) { runScript(path, true); };
    jc::helpers::callFunctionCallback = [](jc::ObjClosure* closure, const std::vector<jc::Value>& args) -> jc::Value {
        if (closure->isBytecode()) {
            jc::Value s = !jc::helpers::nativeSelfStack.empty() ? jc::helpers::nativeSelfStack.back() : jc::Value::none();
            jc::Value c = !jc::helpers::nativeClassStack.empty()
                ? jc::helpers::nativeClassStack.back()
                : (closure->owner_class ? jc::Value(closure->owner_class) : jc::Value::none());
            return vm.callVMFunction(closure->compiledFnIndex, args, closure, s, c);
        }
        if (closure->nativeFn.has_value()) {
            jc::Value s = !jc::helpers::nativeSelfStack.empty() ? jc::helpers::nativeSelfStack.back() : jc::Value::none();
            jc::Value c = !jc::helpers::nativeClassStack.empty()
                ? jc::helpers::nativeClassStack.back()
                : (closure->owner_class ? jc::Value(closure->owner_class) : jc::Value::none());
            jc::helpers::nativeSelfStack.push_back(s);
            jc::helpers::nativeClassStack.push_back(c);
            jc::Value result;
            try {
                auto& fn = std::any_cast<jc::NativeCallable&>(closure->nativeFn);
                result = fn(args);
            } catch (...) {
                jc::helpers::nativeSelfStack.pop_back();
                jc::helpers::nativeClassStack.pop_back();
                throw;
            }
            jc::helpers::nativeSelfStack.pop_back();
            jc::helpers::nativeClassStack.pop_back();
            return result;
        }
        JC2_THROW(RuntimeError, "Invalid closure in callback.");
    };
    jc::helpers::callValueCallback = [](const jc::Value& callee, const std::vector<jc::Value>& args) -> jc::Value {
        if (callee.isFunctionClosure()) {
            return jc::helpers::callFunctionCallback(callee.asFunction(), args);
        }
        if (callee.isType()) {
            jc::ObjTypeDef* td = static_cast<jc::ObjTypeDef*>(callee.asObj());
            if (td->converter) return td->converter(args);
            JC2_THROW(TypeError, "This type object is not callable.");
        }
        if (callee.isClass()) {
            jc::ObjClass* cls = static_cast<jc::ObjClass*>(callee.asObj());
            if (cls->native_allocator) return cls->native_allocator(args);
            auto instance = jc::GcHeap::get().allocate<jc::ObjInstance>();
            jc::Value res(instance);
            jc::GcValueGuard guard(res);
            instance->classDef = cls;
            // ★ 字段默认值初始化 + 用户 init（与 VM 内各实例化路径共用同一实现）
            vm.runFieldInitializersAndInit(cls, res, args);
            return res;
        }
        if (callee.isInstance()) {
            auto [method, owner] = vm.findDunder(callee, "__call__");
            if (method) return vm.callDunder(callee, method, owner, args);
            JC2_THROW(TypeError, "Instance is not callable (no __call__).");
        }
        JC2_THROW(RuntimeError, "Value is not callable.");
    };
    jc::helpers::resolvePathCallback = [exeDir](const std::string& path) -> std::string {
        namespace fs = std::filesystem;
        // 全程走 UTF-8 <-> wide path，不能用 fs::path(std::string)：
        // 它按 ANSI 代码页解释，含 GBK 之外的 Unicode 文件名会触发 Win32 1113。
        auto toU8Path = [](const std::string& s) {
            return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
        };
        auto toU8String = [](const fs::path& p) {
            auto u = p.u8string();
            return std::string(u.begin(), u.end());
        };
        fs::path p = toU8Path(path);
        fs::path exePath = toU8Path(exeDir);
        if (p.is_absolute()) return toU8String(p);

        fs::path cwdPath = fs::current_path() / p;
        std::string cwdResolved;
        try {
            cwdResolved = toU8String(fs::weakly_canonical(cwdPath));
        } catch (const fs::filesystem_error&) {
            cwdResolved = toU8String(cwdPath.lexically_normal());
        }

        std::vector<fs::path> candidates = {
            toU8Path(cwdResolved),
            exePath / p,
            exePath / "modules" / p,
            exePath / "lib" / p
        };
        for (const auto& cp : candidates) {
            std::error_code ec;
            if (fs::exists(cp, ec)) return toU8String(cp);
        }
        return cwdResolved;
        };

    // ★ 清洁版命令行参数解析 (Subcommand 架构)
    std::string command = "";
    std::string scriptPath = "";
    std::string evalStr = "";
    bool runTests = false;
    std::string testPath = "";
    bool compileMode = false;
    std::string compileInput = "";
    std::string compileOutput = "";
    bool stripDebug = false;
    bool compileAsModule = false;
    bool fmtMode = false;
    bool fmtCheck = false;
    std::string fmtPath = "";
    bool lspMode = false;
    bool loadMode = false;
    std::string loadTarget = "";
    bool afterDashDash = false;   // jc2 run script.jc2 -- args...

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (afterDashDash) { jc::g_scriptArgs.push_back(arg); continue; }

        // 1. 全局修饰符 (Flags)
        if (arg == "-q" || arg == "--quiet") { g_quiet = true; continue; }
        if (arg == "--stdio") { continue; } // 兼容 VSCode LanguageClient 自动追加的参数
        if (arg == "-d") { g_showDisasm = true; continue; }
        if (arg == "--ir") { g_showIR = true; continue; }
        if (arg == "--hir") { g_showHIR = true; continue; }
        if (arg == "--mc") { g_showMachineCode = true; continue; }
        if (arg == "--debug") { g_autoDebug = true; continue; }
        if (arg == "--profile") { g_profile = true; std::cout << "Profiler enabled.\n"; continue; }
        if (arg == "--jit") { g_enableJit = true; continue; }

        if (arg == "fmt") { command = "fmt"; fmtMode = true; continue; }

        // 2.5 `--` 之后的参数交给 sys.args()（run / eval / repl；裸 -- 进入 REPL）
        if (arg == "--") {
            if (command.empty()) command = "repl";
            if (command == "run" || command == "eval" || command == "repl" || command == "load") {
                afterDashDash = true;
                continue;
            }
            std::cerr << "-- is only supported for run/eval/repl/load.\n";
            return 1;
        }

        // 3. 识别子命令 (如果尚未确定 command 且当前参数不是横杠开头)
        if (command.empty() && arg[0] != '-') {
            if (arg == "compile" || arg == "test" || arg == "eval" || arg == "help" || arg == "version" || arg == "run" || arg == "repl" || arg == "fmt" || arg == "lsp" || arg == "load") {
                command = arg;
                if (command == "compile") compileMode = true;
                if (command == "test") runTests = true;
                if (command == "fmt") fmtMode = true;
                if (command == "lsp") lspMode = true;
                if (command == "load") loadMode = true;
                continue;
            } else {
                // 智能 Fallback：根据后缀判断是 load 工作区还是 run 脚本
                if (arg.length() >= 4 && arg.substr(arg.length() - 4) == ".jcw") {
                    command = "load";
                    loadMode = true;
                    loadTarget = arg;
                } else {
                    command = "run";
                    scriptPath = arg;
                }
                continue;
            }
        }

        // 4. 处理子命令的特定参数
        if (command == "compile") {
            if (arg == "-o") {
                if (i + 1 < argc) compileOutput = argv[++i];
                else { std::cerr << "Error: -o requires an output file.\n"; return 1; }
            }
            else if (arg == "--strip" || arg == "-s") stripDebug = true;
            else if (arg == "--module" || arg == "-m") compileAsModule = true;
            else if (compileInput.empty() && arg[0] != '-') compileInput = arg;
            else if (compileOutput.empty() && arg[0] != '-') compileOutput = arg;
            else { std::cerr << "Unknown argument for compile: " << arg << "\n"; return 1; }
        }
        else if (command == "test") {
            if (testPath.empty() && arg[0] != '-') testPath = arg;
            else { std::cerr << "Unknown argument for test: " << arg << "\n"; return 1; }
        }
        else if (command == "eval") {
            if (evalStr.empty()) evalStr = arg;
            else { std::cerr << "Unknown argument for eval: " << arg << "\n"; return 1; }
        }
        else if (command == "help") {
            if (arg[0] != '-') {
                bool found = true;
                std::string text = jc::HelpRouter::helpText(arg, &found, true);
                std::cout << text << "\n";
                return found ? 0 : 1;
            }
        }
        else if (command == "run") {
            if (scriptPath.empty() && arg[0] != '-') scriptPath = arg;
            else { std::cerr << "Unknown argument for run: " << arg << "\n"; return 1; }
        }
        else if (command == "fmt") {
            if (arg == "--check") fmtCheck = true;
            else if (fmtPath.empty() && arg[0] != '-') fmtPath = arg;
            else { std::cerr << "Unknown argument for fmt: " << arg << "\n"; return 1; }
        }
        else if (command == "load") {
            if (loadTarget.empty() && arg[0] != '-') loadTarget = arg;
            else { std::cerr << "Unknown argument for load: " << arg << "\n"; return 1; }
        }
        else if (command == "repl") {
            std::cerr << "Unknown argument for repl: " << arg << "\n"; return 1;
        }
        else {
            std::cerr << "Unknown argument: " << arg << "\n"; return 1;
        }
    }

    // 5. 执行无参数的立即命令
    if (command == "help") { printHelp(); return 0; }
    if (command == "version") { std::cout << jc::VERSION_FULL << "\n"; return 0; }
    if (command == "compile" && compileInput.empty()) { std::cerr << "Error: compile requires an input file.\n"; return 1; }
    if (command == "eval" && evalStr.empty()) { std::cerr << "Error: eval requires an argument.\n"; return 1; }
    if (command == "load" && loadTarget.empty()) { std::cerr << "Error: load requires a workspace name or path.\n"; return 1; }

    // 如果有 lsp 参数，则启动 LSP 服务器并退出
    if (lspMode) {
        jc::lsp::LspServer server;
        server.run();
        return 0;
    }

    // 如果有 fmt 参数，则执行格式化并退出
    if (fmtMode) {
        if (fmtPath.empty()) fmtPath = ".";
        namespace fs = std::filesystem;
        fs::path targetPath = jc::to_path(fmtPath);
        if (!fs::exists(targetPath)) {
            std::cerr << "Error: Path not found -> " << fmtPath << "\n";
            return 1;
        }

        std::vector<fs::path> filesToFormat;
        if (fs::is_directory(targetPath)) {
            for (const auto& entry : fs::recursive_directory_iterator(targetPath)) {
                if (entry.is_regular_file() && jc::from_path(entry.path().extension()) == ".jc2") {
                    filesToFormat.push_back(entry.path());
                }
            }
        } else {
            filesToFormat.push_back(targetPath);
        }

        int unformattedCount = 0;
        for (const auto& path : filesToFormat) {
            std::ifstream file(path);
            if (!file.is_open()) continue;
            std::string code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            file.close();

            std::string formatted = jc::Formatter::format(code);
            if (code != formatted) {
                unformattedCount++;
                if (!fmtCheck) {
                    std::ofstream out(path);
                    out << formatted;
                    out.close();
                    std::cout << "Formatted: " << jc::from_path(path) << "\n";
                } else {
                    std::cout << "Needs formatting: " << jc::from_path(path) << "\n";
                }
            }
        }

        if (fmtCheck) {
            if (unformattedCount > 0) {
                std::cerr << unformattedCount << " file(s) need formatting.\n";
                return 1;
            } else {
                std::cout << "All files are formatted correctly.\n";
                return 0;
            }
        } else {
            std::cout << "Formatting complete. " << unformattedCount << " file(s) changed.\n";
            return 0;
        }
    }

    // 如果有 --compile 参数，则执行编译并退出
    if (compileMode) {
        if (compileOutput.empty()) {
            std::filesystem::path p = jc::to_path(compileInput);
            p.replace_extension(".jcb");
            compileOutput = jc::from_path(p);
        }
        std::string resolvedPath = jc::helpers::safeResolvePath(compileInput);
        if (!std::filesystem::exists(jc::to_path(resolvedPath)))
            resolvedPath = jc::helpers::safeResolvePath(compileInput + ".jc2");
        if (!std::filesystem::exists(jc::to_path(resolvedPath))) {
            std::cerr << "IO Error: Cannot open script '" << compileInput << "'." << std::endl;
            return 1;
        }
        std::ifstream file(jc::to_path(resolvedPath));
        if (!file.is_open()) {
            std::cerr << "IO Error: Cannot open script '" << compileInput << "'." << std::endl;
            return 1;
        }
        std::string code, line;
        while (std::getline(file, line)) code += line + "\n";
        file.close();

        try {
            jc::Lexer lexer(code, resolvedPath);
            auto tokens = lexer.tokenize();
            processDirectives(lexer.directives, resolvedPath);
            jc::Parser parser(tokens, resolvedPath);
            auto ast = parser.parse();

            auto& fns = vm.getCompiledFunctions();
            int startIndex = static_cast<int>(fns.size());

            std::string baseName = jc::from_path(jc::to_path(resolvedPath).stem());
            std::unique_ptr<jc::NamespaceDecl> nsDecl;
            jc::Expr* targetAst = ast.get();

            if (compileAsModule) {
                nsDecl = std::make_unique<jc::NamespaceDecl>(jc::Token(jc::TokenType::IDENTIFIER, baseName, 0), std::move(ast));
                targetAst = nsDecl.get();
            }

            jc::Resolver resolver;
            resolver.resolve(targetAst);

            auto modFn = std::make_shared<jc::CompiledFunction>();
            modFn->name = compileAsModule ? ("<module " + baseName + ">") : "<script>";
            modFn->sourceFile = resolvedPath;
            modFn->arity = 0;
            modFn->maxArity = 0;
            modFn->restName = "";

            jc::IRGraph graph;
            jc::IRBuilder builder(&graph, &fns, nullptr, modFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
            builder.build(targetAst);

            jc::IROptimizer::optimize(&graph);
            jc::RegisterAllocator::allocate(&graph);

            for (auto& target : builder.upvalueTargets) {
                if (target.isLocal && target.localNode) {
                    jc::IRNode* localNode = target.localNode;
                    int upvalIdx = target.index;
                    jc::CompiledFunction* childFn = modFn.get();
                    graph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                        childFn->upvalues[upvalIdx].index = localNode->physicalReg;
                    });
                }
            }

            modFn->localCount = jc::Emitter::emit(&graph, modFn->chunk);
            fns.push_back(modFn);

            // ★ compile 模式下的 -d：只反汇编、不执行。
            //   `run -d` 是"先执行再打印"，对含死循环或副作用的脚本不能拿来量字节码。
            if (g_showDisasm) {
                // 嵌套函数在 emit 期间已经追加进来，最后一个是 modFn 自己
                for (size_t i = static_cast<size_t>(startIndex); i + 1 < fns.size(); ++i) {
                    fns[i]->chunk.disassemble("Function: " + fns[i]->name, g_disasmVerbose);
                }
                modFn->chunk.disassemble(compileAsModule ? "Module Chunk" : "Script Chunk", g_disasmVerbose);
            }

            int count = static_cast<int>(fns.size()) - startIndex;
            jc::BytecodeSerializer::saveJCB(compileOutput, &vm, startIndex, count, stripDebug);
            std::cout << "Successfully compiled '" << compileInput << "' to '" << compileOutput << "'." << std::endl;
            if (stripDebug) std::cout << "Debug information (line numbers, source paths) was stripped." << std::endl;
        } catch (const std::exception& ex) {
            std::cerr << "Compilation Error:\n" << ex.what() << std::endl;
            vm.shutdown();
            return 1;
        }
        vm.shutdown();
        return 0;
    }

    // 如果有 --test 参数，则执行测试套件并退出
    if (runTests) {
        int res = runTestSuite(testPath, exeDir);
        vm.shutdown();
        return res;
    }

    // 如果有 --eval 参数，则直接执行并退出
    if (!evalStr.empty()) {
        try {
            if (g_profile) vm.profileBeginRun();
            jc::Value result = evalCode(evalStr, "<command-line>", false);
            if (!result.isNone()) {
                std::cout << renderForDisplay(result) << std::endl;
            }
        }
        catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
            if (g_profile) vm.printProfileInfo();
            vm.shutdown();
            return 1;
        }
        if (g_profile) vm.printProfileInfo();
        vm.shutdown();
        return 0;
    }

    // 有脚本路径则执行脚本并退出
    if (!scriptPath.empty()) {
        if (g_profile) vm.profileBeginRun();
        runScript(scriptPath);
        if (g_profile) vm.printProfileInfo();
        vm.shutdown();
        return 0;
    }

    auto printBannerTop = []() {
        std::cout << jc::col(jc::Ansi::BRIGHT_CYAN)
            << "=================================================\n"
            << "   " << jc::VERSION_FULL << "\n"
            << "   Developed by Yu Liangyang, Tsinghua University\n"
            << "=================================================\n" << jc::col(jc::Ansi::RESET);
    };

    auto printBannerBottom = []() {
        std::cout << "Type " << jc::col(jc::Ansi::BRIGHT_YELLOW) << "'/help'" << jc::col(jc::Ansi::RESET) << " to browse the documentation." << std::endl;
    };

    auto printBanner = [&]() {
        printBannerTop();
        printBannerBottom();
    };

    if (!g_quiet) printBannerTop();

    if (loadMode) {
        loadWorkspace(loadTarget, g_quiet);
    }

    if (!g_quiet) printBannerBottom();

    while (true) {
        jc::g_interruptRequested.store(false, std::memory_order_relaxed);
        g_sigintCount = 0;

        std::string input;
        if (!g_quiet) std::cout << "\n" << jc::col(jc::Ansi::BOLD) << jc::col(jc::Ansi::BRIGHT_CYAN) << "JC2> " << jc::col(jc::Ansi::RESET);

        jc::g_isWaitingForInput.store(true, std::memory_order_relaxed);
        bool getlineResult = (bool)std::getline(std::cin, input);
        jc::g_isWaitingForInput.store(false, std::memory_order_relaxed);

        if (!getlineResult) {
            bool isInterrupt = jc::g_interruptRequested.load(std::memory_order_relaxed);
            bool isEof = std::cin.eof();
            bool consoleEof = isEof && stdinIsConsole();
            bool alreadyHandled = g_promptInterruptHandled.exchange(false, std::memory_order_relaxed);
            std::cin.clear(); // 清除错误状态

            if (isInterrupt || consoleEof) {
                if (!alreadyHandled) notePromptInterrupt();
                g_promptInterruptHandled.store(false, std::memory_order_relaxed);
                std::cout << "\n";
                continue;
            }
            if (isEof) {
                if (!g_quiet) std::cout << "\nGoodbye!" << std::endl;
                vm.shutdown();
                std::exit(1);
            }

            std::cout << "\n";
            continue;
        }

        g_promptSigintCount.store(0, std::memory_order_relaxed);
        g_promptInterruptHandled.store(false, std::memory_order_relaxed);

        size_t start = input.find_first_not_of(" \t");
        size_t end = input.find_last_not_of(" \t");
        if (start == std::string::npos) continue;
        input = input.substr(start, end - start + 1);

        auto checkInputState = [](const std::string& s, int& braces, int& parens, int& brackets, bool& inStr, bool& isMulti, int& commentNesting) {
            braces = 0; parens = 0; brackets = 0;
            inStr = false; isMulti = false; commentNesting = 0;
            char strQuote = '\0';
            for (size_t i = 0; i < s.length(); ++i) {
                char c = s[i];
                if (commentNesting > 0) {
                    if (c == '/' && i + 1 < s.length() && s[i + 1] == '*') {
                        commentNesting++;
                        i++;
                    } else if (c == '*' && i + 1 < s.length() && s[i + 1] == '/') {
                        commentNesting--;
                        i++;
                    }
                }
                else if (inStr) {
                    if (c == '\\' && i + 1 < s.length()) {
                        i++;
                    }
                    else if (c == strQuote) {
                        if (isMulti) {
                            if (i + 2 < s.length() && s[i + 1] == strQuote && s[i + 2] == strQuote) {
                                inStr = false;
                                isMulti = false;
                                i += 2;
                            }
                        }
                        else {
                            inStr = false;
                        }
                    }
                }
                else {
                    if (c == '/' && i + 1 < s.length() && s[i + 1] == '/') {
                        while (i < s.length() && s[i] != '\n') i++;
                    }
                    else if (c == '/' && i + 1 < s.length() && s[i + 1] == '*') {
                        commentNesting++;
                        i++;
                    }
                    else if (c == 'r' && i + 1 < s.length() && (s[i + 1] == '"' || s[i + 1] == '\'')) {
                        // raw string：r"..." / r'...' / r"TAG(...)TAG"，不能把内容里的引号当字符串分隔符
                        char rq = s[i + 1];
                        i += 2;
                        size_t tagStart = i;
                        while (i < s.length() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_')) i++;
                        if (i < s.length() && s[i] == '(') {
                            std::string delimiter = s.substr(tagStart, i - tagStart);
                            std::string endMarker = ")" + delimiter + rq;
                            size_t pos = s.find(endMarker, i);
                            if (pos != std::string::npos) i = pos + endMarker.length() - 1;
                            else { inStr = true; strQuote = rq; break; }
                        }
                        else {
                            size_t pos = s.find(rq, i);
                            if (pos != std::string::npos) i = pos;
                            else { inStr = true; strQuote = rq; break; }
                        }
                    }
                    else if (c == '"' || c == '\'') {
                        inStr = true;
                        strQuote = c;
                        if (i + 2 < s.length() && s[i + 1] == c && s[i + 2] == c) {
                            isMulti = true;
                            i += 2;
                        }
                        else {
                            isMulti = false;
                        }
                    }
                    else if (c == '{') braces++;
                    else if (c == '}') braces--;
                    else if (c == '(') parens++;
                    else if (c == ')') parens--;
                    else if (c == '[') brackets++;
                    else if (c == ']') brackets--;
                }
            }
            };

        int braces = 0, parens = 0, brackets = 0, commentNesting = 0;
        bool inStr = false, isMulti = false;
        checkInputState(input, braces, parens, brackets, inStr, isMulti, commentNesting);

        // 以 / 或 // 开头（命令/单行注释）且不在任何括号里时，不开启续行模式（否则 /help in 会被 "in" 误判为续行）。
        // 注意：/* 是多行注释开头，仍需续行等待 */。
        bool slashInput = !input.empty() && input[0] == '/' && !(input.length() >= 2 && input[1] == '*');
        bool openBrackets = braces > 0 || parens > 0 || brackets > 0;

        bool inputAborted = false;
        bool isEof = false;
        while (!(slashInput && !openBrackets) && (braces > 0 || parens > 0 || brackets > 0 || (inStr && isMulti) || commentNesting > 0 || (!inStr && commentNesting == 0 && endsWithContinuation(input)))) {
            std::string line;
            if (!g_quiet) std::cout << jc::col(jc::Ansi::BRIGHT_CYAN) << "...  " << jc::col(jc::Ansi::RESET);
            if (!std::getline(std::cin, line)) {
                bool isInterrupt = jc::g_interruptRequested.load(std::memory_order_relaxed);
                isEof = std::cin.eof();
                std::cin.clear();

                if (isInterrupt) {
                    std::cout << "\n";
                    isEof = false; // 忽略由 Ctrl+C 引起的 EOF
                    inputAborted = true;
                    break;
                }
                if (isEof) {
                    inputAborted = true;
                    break;
                }
                std::cout << "\n";
                inputAborted = true;
                break;
            }
            input += "\n" + line;
            checkInputState(input, braces, parens, brackets, inStr, isMulti, commentNesting);
        }
        if (inputAborted && isEof) {
            if (!g_quiet) std::cout << "\nGoodbye!" << std::endl;
            vm.shutdown();
            std::exit(1);
        }
        if (inputAborted) continue;

        if (input.length() >= 2 && input[0] == '/' && input[1] == '/') continue;

        if (!input.empty() && input[0] == '/' && (input.length() == 1 || (input[1] != '/' && input[1] != '*'))) {
            // ★ 统一开关命令簇 /set <switch> on|off
            auto applySwitch = [&](const std::string& name, bool on) -> bool {
                if (name == "jit") { g_enableJit = on; }
                else if (name == "debug") { g_autoDebug = on; }
                else if (name == "ir") { g_showIR = on; }
                else if (name == "hir") { g_showHIR = on; }
                else if (name == "mc") { g_showMachineCode = on; }
                else if (name == "disasm") { g_showDisasm = on; if (on) g_disasmVerbose = false; }
                else if (name == "profile") { g_profile = on; }
                else if (name == "color") { jc::colorsEnabled = on; }
                else if (name == "none") { g_showNone = on; }
                else if (name == "silent") { g_silentRepl = on; }
                else return false;
                return true;
            };

            if (input.substr(0, 5) == "/set ") {
                std::string rest = input.substr(5);
                size_t sp = rest.find(' ');
                if (sp == std::string::npos) { std::cout << "Usage: /set <switch> on|off  (or /set disasm verbose|compact)\n"; continue; }
                std::string name = rest.substr(0, sp);
                std::string val = rest.substr(sp + 1);
                size_t vs = val.find_first_not_of(" \t");
                if (vs != std::string::npos) val = val.substr(vs);
                if (name == "disasm" && (val == "verbose" || val == "compact")) {
                    g_showDisasm = true;
                    g_disasmVerbose = (val == "verbose");
                    std::cout << "Disassembly mode: " << val << ".\n";
                    continue;
                }
                bool on;
                if (val == "on") on = true;
                else if (val == "off") on = false;
                else { std::cout << "Usage: /set <switch> on|off  (or /set disasm verbose|compact)\n"; continue; }
                if (!applySwitch(name, on)) {
                    std::cout << "Unknown switch '" << name << "'. Available: jit, debug, ir, hir, mc, disasm, profile, color, none, silent\n";
                } else {
                    std::cout << "Switch '" << name << "' " << (on ? "enabled" : "disabled") << ".\n";
                }
                continue;
            }
            // 高频别名
            if (input == "/jit on") { applySwitch("jit", true); std::cout << "JIT Compilation enabled.\n"; continue; }
            if (input == "/jit off") { applySwitch("jit", false); std::cout << "JIT Compilation disabled.\n"; continue; }
            if (input == "/debug on") { applySwitch("debug", true); std::cout << "Interactive Step-Debugger enabled.\n"; continue; }
            if (input == "/debug off") { applySwitch("debug", false); std::cout << "Interactive Step-Debugger disabled.\n"; continue; }
            if (input == "/exit" || input == "/quit") break;
            if (input == "/help") { printHelp(); continue; }
            if (input == "/version") { std::cout << jc::VERSION_FULL << "\n"; continue; }
            if (input.substr(0, 6) == "/help ") { printHelpTopic(input.substr(6)); continue; }
            if (input == "/clear") {
                vm.clearGlobals();
                vm.setGlobal("PI", jc::Value(3.14159265358979323846));
                vm.setGlobal("E", jc::Value(2.71828182845904523536));
                vm.setGlobal("i", jc::Value(jc::Complex(0.0, 1.0)));
                vm.setGlobal("I", jc::Value(jc::Complex(0.0, 1.0)));
                vm.setGlobal("ANS", jc::Value::none());
                std::cout << "All variables cleared (system constants and types restored).\n";
                continue;
            }
            if (input == "/cls") {
#ifdef _WIN32
                std::system("cls");
#else
                std::system("clear");
#endif
                printBanner();
                continue;
            }
            if (input == "/pwd") {
                std::cout << "  Script dir:    " << jc::g_cwd() << std::endl;
                std::cout << "  Workspace dir: " << getWorkspaceDir() << std::endl;
                continue;
            }
            if (input == "/run") {
                std::cout << "Usage: /run <script.jc2>\n";
                continue;
            }
            if (input.substr(0, 5) == "/run ") {
                std::string path = input.substr(5);
                size_t ps = path.find_first_not_of(" \t");
                if (ps == std::string::npos) { std::cout << "Usage: /run <script.jc2>\n"; continue; }
                path = path.substr(ps);
                runScript(path);
                continue;
            }
            if (input.substr(0, 4) == "/ws ") {
                std::string cmd = input.substr(4);
                size_t s = cmd.find_first_not_of(" \t");
                if (s != std::string::npos) cmd = cmd.substr(s);
                else cmd = "";

                if (cmd == "list") {
                    listWorkspaces();
                } else if (cmd == "pwd") {
                    std::cout << "  Script dir:    " << jc::g_cwd() << std::endl;
                    std::cout << "  Workspace dir: " << getWorkspaceDir() << std::endl;
                } else if (cmd.substr(0, 4) == "set ") {
                    std::string path = cmd.substr(4);
                    size_t ps = path.find_first_not_of(" \t");
                    if (ps != std::string::npos) path = path.substr(ps);

                    if (path == "default") {
                        jc::g_workspacePath = "";
                    } else {
                        namespace fs = std::filesystem;
                        fs::path dir = jc::to_path(path);
                        if (!dir.is_absolute()) dir = jc::to_path(jc::g_cwd()) / dir;
                        if (!fs::exists(dir)) fs::create_directories(dir);
                        auto u8str = fs::weakly_canonical(dir).u8string();
                        jc::g_workspacePath = std::string(u8str.begin(), u8str.end());
                    }
                    std::cout << "  Script dir:    " << jc::g_cwd() << std::endl;
                    std::cout << "  Workspace dir: " << getWorkspaceDir() << std::endl;
                } else if (cmd.substr(0, 5) == "save ") {
                    std::string name = cmd.substr(5);
                    s = name.find_first_not_of(" \t");
                    if (s != std::string::npos) name = name.substr(s);
                    saveWorkspace(name.empty() ? "default" : name);
                } else if (cmd == "save") {
                    saveWorkspace("default");
                } else if (cmd.substr(0, 5) == "load ") {
                    std::string name = cmd.substr(5);
                    s = name.find_first_not_of(" \t");
                    if (s != std::string::npos) name = name.substr(s);
                    loadWorkspace(name.empty() ? "default" : name);
                } else if (cmd == "load") {
                    loadWorkspace("default");
                } else if (cmd.substr(0, 6) == "merge ") {
                    std::string name = cmd.substr(6);
                    s = name.find_first_not_of(" \t");
                    if (s != std::string::npos) name = name.substr(s);
                    loadWorkspace(name.empty() ? "default" : name, false, true, false);
                } else if (cmd == "merge") {
                    loadWorkspace("default", false, true, false);
                } else if (cmd.substr(0, 5) == "info ") {
                    std::string name = cmd.substr(5);
                    s = name.find_first_not_of(" \t");
                    if (s != std::string::npos) name = name.substr(s);
                    loadWorkspace(name.empty() ? "default" : name, false, false, true);
                } else if (cmd == "info") {
                    loadWorkspace("default", false, false, true);
                } else if (cmd.substr(0, 7) == "delete ") {
                    std::string name = cmd.substr(7);
                    s = name.find_first_not_of(" \t");
                    if (s != std::string::npos) name = name.substr(s);
                    if (!name.empty()) deleteWorkspace(name);
                    else std::cerr << "Error: /ws delete requires a workspace name.\n";
                } else {
                    std::cout << "Unknown /ws command. Use: /ws save, /ws load, /ws merge, /ws info, /ws list, /ws delete, /ws pwd, /ws set\n";
                }
                continue;
            }
            if (input.substr(0, 8) == "/delete ") {
                std::string varName = input.substr(8);
                size_t s = varName.find_first_not_of(" \t");
                size_t e = varName.find_last_not_of(" \t");
                if (s != std::string::npos) varName = varName.substr(s, e - s + 1);
                else varName = "";

                if (!varName.empty() && varName[0] == '@') {
                    std::string mName = "<macro_" + varName.substr(1) + ">";
                    vm.removeGlobal(mName);
                    std::cout << "Macro '" << varName.substr(1) << "' forcefully deleted.\n";
                } else {
                    vm.removeGlobal(varName);
                    std::cout << "Variable '" << varName << "' forcefully deleted.\n";
                }
                continue;
            }
            if (input == "/about") {
                std::cout << jc::col(jc::Ansi::BRIGHT_CYAN) << "===========================================================\n"
                          << jc::col(jc::Ansi::BOLD) << jc::col(jc::Ansi::WHITE)
                          << "  About Junk Calculator 2\n"
                          << jc::col(jc::Ansi::RESET) << jc::col(jc::Ansi::BRIGHT_CYAN)
                          << "-----------------------------------------------------------\n"
                          << jc::col(jc::Ansi::WHITE)
                          << "  A high-performance, zero-dependency mathematical scripting\n"
                          << "  language and virtual machine, built entirely from scratch.\n"
                          << "  GitHub: " << jc::col(jc::Ansi::BRIGHT_BLUE) << "https://github.com/YuDan256/JunkCalculator2\n\n"
                          << jc::col(jc::Ansi::WHITE)
                          << "  Sister Project:\n"
                          << jc::col(jc::Ansi::BRIGHT_GREEN)
                          << "  ✦ SCORIVM - A compiled language with pure Latin keywords.\n"
                          << jc::col(jc::Ansi::WHITE)
                          << "    GitHub: " << jc::col(jc::Ansi::BRIGHT_BLUE) << "https://github.com/YuDan256/Scorivm\n"
                          << jc::col(jc::Ansi::BRIGHT_CYAN)
                          << "===========================================================\n"
                          << jc::col(jc::Ansi::RESET);
                continue;
            }
            if (input == "/gc") {
                jc::SymExpr::cleanupPool();
                if (jc::VM::activeVM) jc::VM::activeVM->setGlobal("ANS", jc::Value::none());
                int freed = jc::collectGarbageToFixedPoint();
                std::cout << "Garbage collected: " << freed << " object(s) freed.\n";
                continue;
            }
            if (input == "/gcinfo") {
                auto& heap = jc::GcHeap::get();
                std::cout << "--- GC Status ---\n"
                          << "  Tracked objects:     " << heap.trackedCount() << "\n"
                          << "  Allocs since GC:     " << heap.allocsSinceGc() << "\n"
                          << "  Next GC threshold:   " << heap.threshold() << "\n"
                          << "-----------------\n";
                continue;
            }
            if (input == "\x2f\x65\x67\x67") {
                static constexpr std::array<std::string_view, 10> e = {
                    "V nz n Whax Pnyphyngbe. Jung qvq lbh rkcrpg, negvsvpvny vagryyvtrapr?",
                    "Gurer vf ab Rnfgre rtt urer! Tb qb fbzr zngu.",
                    "Bar zna'f whax vf nabgure zna'f Ghevat-pbzcyrgr ynathntr.",
                    "V jnf tbvat gb gryy n wbxr, ohg gur Tneontr Pbyyrpgbe fjrcg vg njnl.",
                    "Qvivqvat ol mreb vf whfg n zlgu vairagrq ol zngurzngvpvnaf gb fpner pnyphyngbef.",
                    "Frtzragngvba snhyg (pber qhzcrq)... Whfg xvqqvat, V jnf erjevggra va Ehfg. Jnvg, ab V jnfa'g!",
                    "0.1 + 0.2 == 0.3 vf SNYFR. V nz n Whax Pnyphyngbe, abg n yvne.",
                    "Gur Ertvfgre IZ vf gnxvat n pbssrr oernx. Cyrnfr glcr tragyl.",
                    "Gb haqrefgnaq erphefvba, lbh zhfg svefg glcr /rtt.",
                    "Reebe 418: V nz n pnyphyngbe, abg n grncbg."
                };
                static std::random_device a;
                static std::mt19937 b(a());
                static std::uniform_int_distribution<std::size_t> d(0, e.size() - 1);
                std::string_view t = e[d(b)];
                std::string o;
                o.reserve(t.size());
                for (char c : t) {
                    if (c >= 'a' && c <= 'z') o += (c - 'a' + 13) % 26 + 'a';
                    else if (c >= 'A' && c <= 'Z') o += (c - 'A' + 13) % 26 + 'A';
                    else o += c;
                }
                std::cout << o << '\n';
                continue;
            }

            std::cerr << jc::col(jc::Ansi::BRIGHT_RED) << "Unknown command: " << input << jc::col(jc::Ansi::RESET) << "\nType '/help' to browse the documentation.\n";
            continue;
        }

        try {
            if (g_profile) vm.profileBeginRun();
            jc::Value result = evalCode(input, "REPL", false);
            if (!result.isNone()) {
                vm.setGlobal("ANS", result);
            }
            if (!g_silentRepl && (!result.isNone() || g_showNone)) {
                std::string typeColor;

                if (result.isNumber() || result.isObjType(jc::ObjType::BIGINT) || result.isObjType(jc::ObjType::FRACTION)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_YELLOW);
                } else if (result.isObjType(jc::ObjType::COMPLEX)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_MAGENTA);
                } else if (result.isObjType(jc::ObjType::STRING)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_GREEN);
                } else if (result.isObjType(jc::ObjType::REAL_MATRIX)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_YELLOW);
                } else if (result.isObjType(jc::ObjType::COMPLEX_MATRIX)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_MAGENTA);
                } else if (result.isObjType(jc::ObjType::SYM_MATRIX)) {
                    typeColor = jc::col(jc::Ansi::WHITE);
                } else if (result.isObjType(jc::ObjType::CLOSURE) || result.isObjType(jc::ObjType::CLASS)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_BLUE);
                } else if (result.isObjType(jc::ObjType::INSTANCE)) {
                    typeColor = jc::col(jc::Ansi::BRIGHT_CYAN);
                } else if (result.isObjType(jc::ObjType::DICT) || result.isObjType(jc::ObjType::LIST) || result.isObjType(jc::ObjType::SET)) {
                    typeColor = jc::col(jc::Ansi::CYAN);
                } else if (result.isNone()) {
                    typeColor = jc::col(jc::Ansi::GRAY);
                } else {
                    typeColor = jc::col(jc::Ansi::WHITE); // SymExpr 等
                }

                std::cout << typeColor << renderForDisplay(result) << jc::col(jc::Ansi::RESET) << std::endl;
            }
            if (g_profile) {
                vm.printProfileInfo();
                vm.clearProfileData();
            }
        }
        catch (const jc::EngineInterruptError&) {
            finishHardKill();
            std::cerr << "^C KeyboardInterrupt" << std::endl;
            if (g_profile) {
                vm.printProfileInfo();
                vm.clearProfileData();
            }
        }
        catch (const std::exception& e) {
            std::cerr << jc::col(jc::Ansi::BRIGHT_RED)
                << e.what() << jc::col(jc::Ansi::RESET) << std::endl;
            if (g_profile) {
                vm.printProfileInfo();
                vm.clearProfileData();
            }
        }
    }

    if (!g_quiet) std::cout << "\nGoodbye!" << std::endl;
    if (g_profile) vm.printProfileInfo();
    vm.shutdown();
    return 0;
}
