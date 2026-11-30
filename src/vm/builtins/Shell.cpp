#include "vm/BuiltinRegistry.h"
#include "cas/SymEval.h"
#include "cas/SymIRCodegen.h"
#include "cas/Integration.h"
#include "cas/Factorization.h"
#include "frontend/Highlight.h"          // ★ highlightCode(), colorsEnabled
#include "frontend/Utf8.h"
#include "frontend/Lexer.h"
#include "frontend/Parser.h"
#include "compiler/Resolver.h"
#include "compiler/IRBuilder.h"
#include "compiler/IROptimizer.h"
#include "compiler/RegisterAllocator.h"
#include "compiler/Emitter.h"
#include "vm/VM.h"
#include "memory/GcHeap.h"
#include "vm/HelpRouter.h"         // ★ HelpRouter, DynamicHelp
#include "vm/PredefinedClasses.h"
#include "frontend/ASTConverter.h"
#ifdef _MSC_VER
#pragma warning(disable: 4702)
#endif
#include <algorithm>
#include <set>
#include <cctype>
#include <chrono>               // ★ clock() — high_resolution_clock
#include <filesystem>
#include <cstdlib>
#include "utils/RuntimeInfo.h"
#include <cmath>
#include <functional>
#include <iomanip>
#include <iostream>
#include <numeric>              // ★ std::gcd (如果用到)
#include <random>
#include <sstream>
#include <thread>               // ★ sleep() — std::this_thread::sleep_for

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#endif

#include <filesystem>           // ★ Phase 2: file I/O
#include <fstream>              // ★ Phase 2: file I/O
#include <cstdlib>              // ★ std::system


#include "vm/internal/BuiltinPrelude.h"

namespace jc {

using namespace helpers;

// =================================================================
// [Phase 3] 终极系统 Shell 与绘图 (取代 Evaluator 专属函数)
// =================================================================
struct ExecOutcome {
    int code = -1;
    std::string out;
    std::string err;
    bool timedOut = false;
};

#ifdef _WIN32
static std::wstring utf8ToWide(const std::string& text) {
    return to_path(text).wstring();
}

static std::wstring execQuoteArg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    bool need = false;
    for (wchar_t c : arg) if (c == L' ' || c == L'\t' || c == L'"') need = true;
    if (!need) return arg;
    std::wstring out = L"\"";
    int backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') { ++backslashes; }
        else if (c == L'"') {
            out.append(static_cast<size_t>(backslashes * 2 + 1), L'\\');
            out += L'"';
            backslashes = 0;
        } else {
            out.append(static_cast<size_t>(backslashes), L'\\');
            backslashes = 0;
            out += c;
        }
    }
    out.append(static_cast<size_t>(backslashes * 2), L'\\');
    out += L'"';
    return out;
}

#ifdef _WIN32
static bool execIsValidUtf8(const std::string& raw) {
    if (raw.empty()) return true;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(),
                               static_cast<int>(raw.size()), nullptr, 0) > 0;
}

static bool utf8ToWideString(const std::string& raw, std::wstring& out) {
    if (raw.empty()) {
        out.clear();
        return true;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(),
                                   static_cast<int>(raw.size()), nullptr, 0);
    if (wlen <= 0) return false;
    out.resize(static_cast<size_t>(wlen));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(),
                               static_cast<int>(raw.size()), out.data(), wlen) == wlen;
}

static std::string execCodepageToUtf8(const std::string& raw, UINT cp) {
    if (raw.empty()) return raw;
    int wlen = MultiByteToWideChar(cp, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (wlen <= 0) return raw;
    std::wstring wide(static_cast<size_t>(wlen), L'\0');
    if (MultiByteToWideChar(cp, 0, raw.data(), static_cast<int>(raw.size()),
                            wide.data(), wlen) <= 0) {
        return raw;
    }
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wlen, nullptr, 0, nullptr, nullptr);
    if (u8len <= 0) return raw;
    std::string out(static_cast<size_t>(u8len), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), wlen, out.data(), u8len,
                            nullptr, nullptr) <= 0) {
        return raw;
    }
    return out;
}
#endif

static std::string execDecodeOutput(const std::string& raw, const std::string& encoding) {
#ifdef _WIN32
    if (encoding == "utf-8" || encoding == "utf8") return raw;
    if (encoding == "auto") {
        if (execIsValidUtf8(raw)) return raw;
        UINT cp = GetOEMCP();
        std::string out = execCodepageToUtf8(raw, cp);
        if (out != raw) return out;
        return execCodepageToUtf8(raw, GetACP());
    }
    UINT cp = CP_ACP;
    if (encoding == "gbk" || encoding == "cp936") cp = 936;
    else if (encoding == "ansi") cp = GetACP();
    else if (encoding == "oem") cp = GetOEMCP();
    else if (encoding == "system") cp = GetConsoleOutputCP() ? GetConsoleOutputCP() : GetOEMCP();
    return execCodepageToUtf8(raw, cp);
#else
    (void)encoding;
    return raw;
#endif
}

static ExecOutcome execProcess(const std::string& program, const std::vector<std::string>& args,
                               const std::string& cwd, const std::map<std::string, std::string>& env,
                               const std::string& input, int timeoutMs, bool useShell) {
    ExecOutcome result;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr, errR = nullptr, errW = nullptr;
    auto closeAll = [&]() {
        auto c = [](HANDLE& h) { if (h) { CloseHandle(h); h = nullptr; } };
        c(inR); c(inW); c(outR); c(outW); c(errR); c(errW);
    };
    if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0) || !CreatePipe(&errR, &errW, &sa, 0)) {
        closeAll();
        JC2_THROW(IOError, "sys.exec(): failed to create pipes.");
    }
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdLine;
    if (useShell) {
        cmdLine = L"cmd.exe /C ";
        cmdLine += utf8ToWide(program);
        for (const auto& a : args) { cmdLine += L' '; cmdLine += utf8ToWide(a); }
    } else {
        cmdLine = execQuoteArg(utf8ToWide(program));
        for (const auto& a : args) { cmdLine += L' '; cmdLine += execQuoteArg(utf8ToWide(a)); }
    }
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    std::wstring cwdW;
    if (!cwd.empty()) cwdW = utf8ToWide(cwd);

    std::vector<wchar_t> envBlock;
    if (!env.empty()) {
        std::map<std::wstring, std::wstring> merged;
        LPWCH cur = GetEnvironmentStringsW();
        if (cur) {
            for (wchar_t* p = cur; *p; p += wcslen(p) + 1) {
                std::wstring entry(p);
                size_t eq = entry.find(L'=');
                if (eq != std::wstring::npos && eq > 0) merged[entry.substr(0, eq)] = entry.substr(eq + 1);
            }
            FreeEnvironmentStringsW(cur);
        }
        for (const auto& [k, v] : env) merged[utf8ToWide(k)] = utf8ToWide(v);
        std::vector<std::pair<std::wstring, std::wstring>> sorted(merged.begin(), merged.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
            return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0;
        });
        for (const auto& [k, v] : sorted) {
            std::wstring entry = k + L'=' + v + L'\0';
            envBlock.insert(envBlock.end(), entry.begin(), entry.end());
        }
        envBlock.push_back(L'\0');
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inR;
    si.hStdOutput = outW;
    si.hStdError = errW;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | (envBlock.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT),
                             envBlock.empty() ? nullptr : envBlock.data(),
                             cwdW.empty() ? nullptr : cwdW.c_str(), &si, &pi);
    if (!ok) {
        DWORD e = GetLastError();
        closeAll();
        JC2_THROW(IOError, "sys.exec(): failed to start '" + program + "' (Win32 error " + std::to_string(e) + ").");
    }
    CloseHandle(inR); inR = nullptr;
    CloseHandle(outW); outW = nullptr;
    CloseHandle(errW); errW = nullptr;

    if (!input.empty()) {
        DWORD written = 0;
        WriteFile(inW, input.data(), static_cast<DWORD>(input.size()), &written, nullptr);
    }
    CloseHandle(inW); inW = nullptr;

    std::thread outThread([&]() {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(outR, buf, sizeof(buf), &n, nullptr) && n > 0) result.out.append(buf, n);
    });
    std::thread errThread([&]() {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(errR, buf, sizeof(buf), &n, nullptr) && n > 0) result.err.append(buf, n);
    });

    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs > 0 ? static_cast<DWORD>(timeoutMs) : INFINITE);
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        result.timedOut = true;
    }
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    result.code = result.timedOut ? -1 : static_cast<int>(code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    outThread.join();
    errThread.join();
    CloseHandle(outR); outR = nullptr;
    CloseHandle(errR); errR = nullptr;
    closeAll();
    return result;
}
#else
static ExecOutcome execProcess(const std::string& program, const std::vector<std::string>& args,
                               const std::string& cwd, const std::map<std::string, std::string>& env,
                               const std::string& input, int timeoutMs, bool useShell) {
    ExecOutcome result;
    int inPipe[2], outPipe[2], errPipe[2];
    if (pipe(inPipe) != 0 || pipe(outPipe) != 0 || pipe(errPipe) != 0) {
        JC2_THROW(IOError, "sys.exec(): failed to create pipes.");
    }
    std::vector<std::string> argvStore;
    if (useShell) { argvStore = {"/bin/sh", "-c", program}; }
    else { argvStore.push_back(program); for (const auto& a : args) argvStore.push_back(a); }
    std::vector<char*> argv;
    for (auto& a : argvStore) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        JC2_THROW(IOError, "sys.exec(): fork failed.");
    }
    if (pid == 0) {
        dup2(inPipe[0], STDIN_FILENO);
        dup2(outPipe[1], STDOUT_FILENO);
        dup2(errPipe[1], STDERR_FILENO);
        close(inPipe[0]); close(inPipe[1]);
        close(outPipe[0]); close(outPipe[1]);
        close(errPipe[0]); close(errPipe[1]);
        if (!cwd.empty()) { if (chdir(cwd.c_str()) != 0) _exit(127); }
        for (const auto& [k, v] : env) setenv(k.c_str(), v.c_str(), 1);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(inPipe[0]); close(outPipe[1]); close(errPipe[1]);
    if (!input.empty()) {
        size_t off = 0;
        while (off < input.size()) {
            ssize_t n = write(inPipe[1], input.data() + off, input.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
    }
    close(inPipe[1]);

    std::thread outThread([&]() {
        char buf[4096];
        ssize_t n = 0;
        while ((n = read(outPipe[0], buf, sizeof(buf))) > 0) result.out.append(buf, static_cast<size_t>(n));
    });
    std::thread errThread([&]() {
        char buf[4096];
        ssize_t n = 0;
        while ((n = read(errPipe[0], buf, sizeof(buf))) > 0) result.err.append(buf, static_cast<size_t>(n));
    });

    int status = 0;
    if (timeoutMs > 0) {
        int waited = 0;
        while (waited < timeoutMs) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) break;
            usleep(10000);
            waited += 10;
        }
        if (waited >= timeoutMs) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            result.timedOut = true;
        }
    } else {
        waitpid(pid, &status, 0);
    }
    result.code = result.timedOut ? -1 : (WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    outThread.join();
    errThread.join();
    close(outPipe[0]); close(errPipe[0]);
    return result;
}
#endif

void BuiltinRegistry::registerSystemShell() {
    regModule(sys_ns, "system", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString())
            JC2_THROW(TypeError, "sys.system() expects a command string.");
#ifdef _WIN32
        std::wstring wideCommand;
        if (!utf8ToWideString(args[0].asString(), wideCommand))
            JC2_THROW(RuntimeError, "sys.system(): command is not valid UTF-8.");
        int rc = _wsystem(wideCommand.c_str());
        return Value::fromInt32(rc);
#else
        int rc = std::system(args[0].asString().c_str());
        if (WIFEXITED(rc)) return Value::fromInt32(WEXITSTATUS(rc));
        if (WIFSIGNALED(rc)) return Value::fromInt32(128 + WTERMSIG(rc));
        return Value::fromInt32(rc);
#endif
        }, {"command"});

    regModule(sys_ns, "exec", { 1, 2, 3 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString())
            JC2_THROW(TypeError, "sys.exec() expects a program name.");
        std::string program = args[0].asString();
        std::vector<std::string> argv;
        std::string cwd, input;
        int timeoutMs = 0;
        bool useShell = false;
        std::string encoding = "auto";
        std::map<std::string, std::string> env;
        Value opts;

        auto readArgs = [&](const Value& v) {
            if (!v.isObjType(ObjType::LIST))
                JC2_THROW(TypeError, "sys.exec() args must be a list of strings.");
            for (const auto& item : static_cast<ObjList*>(v.asObj())->vec) {
                if (!item.isString()) JC2_THROW(TypeError, "sys.exec() args must be strings.");
                argv.push_back(item.asString());
            }
        };
        auto readOpts = [&](const Value& v) {
            if (!v.isObjType(ObjType::DICT))
                JC2_THROW(TypeError, "sys.exec() options must be a dict.");
            static const std::set<std::string> allowed = {"cwd", "env", "stdin", "timeoutMs", "shell", "encoding"};
            for (const auto& [k, val] : static_cast<ObjDict*>(v.asObj())->entries()) {
                if (!k.isString() || !allowed.count(k.asString()))
                    JC2_THROW(TypeError, "Unknown sys.exec option: '" + k.toRepr() + "'");
            }
            Value x = helpDictGet(v, "cwd");
            if (!x.isNone()) { if (!x.isString()) JC2_THROW(TypeError, "sys.exec cwd must be a string."); cwd = x.asString(); }
            x = helpDictGet(v, "stdin");
            if (!x.isNone()) { if (!x.isString()) JC2_THROW(TypeError, "sys.exec stdin must be a string."); input = x.asString(); }
            x = helpDictGet(v, "timeoutMs");
            if (!x.isNone()) {
                if (!x.isNumber()) JC2_THROW(TypeError, "sys.exec timeoutMs must be a number.");
                timeoutMs = static_cast<int>(std::round(x.asFloat()));
            }
            x = helpDictGet(v, "shell");
            if (!x.isNone()) {
                if (!x.isBool()) JC2_THROW(TypeError, "sys.exec shell must be a bool.");
                useShell = x.asBool();
            }
            x = helpDictGet(v, "encoding");
            if (!x.isNone()) {
                if (!x.isString()) JC2_THROW(TypeError, "sys.exec encoding must be a string.");
                encoding = x.asString();
                std::string e = encoding;
                for (char& ch : e) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                static const std::set<std::string> encAllowed = {
                    "auto", "utf-8", "utf8", "gbk", "cp936", "ansi", "oem", "system"
                };
                if (!encAllowed.count(e)) {
                    JC2_THROW(TypeError, "sys.exec unknown encoding '" + encoding
                              + "' (expected auto, utf-8, gbk, ansi, oem or system).");
                }
                encoding = e;
            }
            x = helpDictGet(v, "env");
            if (!x.isNone()) {
                if (!x.isObjType(ObjType::DICT)) JC2_THROW(TypeError, "sys.exec env must be a dict.");
                for (const auto& [k, val] : static_cast<ObjDict*>(x.asObj())->entries()) {
                    if (!k.isString() || !val.isString())
                        JC2_THROW(TypeError, "sys.exec env keys and values must be strings.");
                    env[k.asString()] = val.asString();
                }
            }
        };

        if (args.size() == 2) {
            if (args[1].isObjType(ObjType::LIST)) readArgs(args[1]);
            else readOpts(args[1]);
        }
        if (args.size() == 3) {
            readArgs(args[1]);
            readOpts(args[2]);
        }
        if (timeoutMs < 0) JC2_THROW(MathError, "sys.exec timeoutMs cannot be negative.");

        ExecOutcome res = execProcess(program, argv, cwd, env, input, timeoutMs, useShell);
        res.out = execDecodeOutput(res.out, encoding);
        res.err = execDecodeOutput(res.err, encoding);
        ObjDict* out = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(out);
        out->set(Value("code"), Value::fromInt32(res.code));
        out->set(Value("stdout"), Value(res.out));
        out->set(Value("stderr"), Value(res.err));
        out->set(Value("timedOut"), Value(res.timedOut));
        return Value(out);
        }, {"program", "args", "options"});

    regModule(sys_ns, "resetConst", { 0 }, [this](const std::vector<Value>&) -> Value {
        // ★ 常量已归 math 命名空间（math.PI / math.E / math.i / math.I），
        //   不再往全局注入裸名，避免 `for (i in ...)` 之类的顶层循环覆写虚数单位。
        populateMathConstants();
        if (helpers::setGlobalCallback) {
            helpers::setGlobalCallback("ANS", Value::none());
        }
        return Value::none();
        }, {});

    regModule(sys_ns, "resetType", { 0 }, [](const std::vector<Value>&) -> Value {
        if (VM::activeVM) {
            VM::activeVM->setGlobal("any", VM::activeVM->getBuiltinValue("any"));
            VM::activeVM->setGlobal("never", VM::activeVM->getBuiltinValue("never"));
            VM::activeVM->setGlobal("int", VM::activeVM->getBuiltinValue("int"));
            VM::activeVM->setGlobal("float", VM::activeVM->getBuiltinValue("float"));
            VM::activeVM->setGlobal("real", VM::activeVM->getBuiltinValue("real"));
            VM::activeVM->setGlobal("number", VM::activeVM->getBuiltinValue("number"));
            VM::activeVM->setGlobal("exact", VM::activeVM->getBuiltinValue("exact"));
            VM::activeVM->setGlobal("string", VM::activeVM->getBuiltinValue("string"));
            VM::activeVM->setGlobal("bool", VM::activeVM->getBuiltinValue("bool"));
            VM::activeVM->setGlobal("none_type", VM::activeVM->getBuiltinValue("none_type"));
            VM::activeVM->setGlobal("list", VM::activeVM->getBuiltinValue("list"));
            VM::activeVM->setGlobal("dict", VM::activeVM->getBuiltinValue("dict"));
            VM::activeVM->setGlobal("set", VM::activeVM->getBuiltinValue("set"));
            VM::activeVM->setGlobal("fraction", VM::activeVM->getBuiltinValue("fraction"));
            VM::activeVM->setGlobal("complex", VM::activeVM->getBuiltinValue("complex"));
            VM::activeVM->setGlobal("basenum", VM::activeVM->getBuiltinValue("basenum"));
            VM::activeVM->setGlobal("symbolic", VM::activeVM->getBuiltinValue("symbolic"));
            VM::activeVM->setGlobal("realmatrix", VM::activeVM->getBuiltinValue("realmatrix"));
            VM::activeVM->setGlobal("complexmatrix", VM::activeVM->getBuiltinValue("complexmatrix"));
            VM::activeVM->setGlobal("symmatrix", VM::activeVM->getBuiltinValue("symmatrix"));
            VM::activeVM->setGlobal("matrix", VM::activeVM->getBuiltinValue("matrix"));
            VM::activeVM->setGlobal("function", VM::activeVM->getBuiltinValue("function"));
            VM::activeVM->setGlobal("class_type", VM::activeVM->getBuiltinValue("class_type"));
            VM::activeVM->setGlobal("instance", VM::activeVM->getBuiltinValue("instance"));
            VM::activeVM->setGlobal("namespace_type", VM::activeVM->getBuiltinValue("namespace_type"));
            VM::activeVM->setGlobal("type", VM::activeVM->getBuiltinValue("type"));
            VM::activeVM->setGlobal("slice", VM::activeVM->getBuiltinValue("slice"));
            VM::activeVM->setGlobal("task", VM::activeVM->getBuiltinValue("task"));
        }
        return Value::none();
        }, {});

    regModule(sys_ns, "setWorkspace", { 1 }, [](const std::vector<Value>& args) -> Value {
        std::string p = args[0].asString();
        if (p == "default") {
            g_workspacePath = "";
        }
        else {
            namespace fs = std::filesystem;
            fs::path dir = to_path(p);
            if (!dir.is_absolute()) dir = to_path(g_cwd()) / dir;
            if (!fs::exists(dir)) fs::create_directories(dir);
            auto u8str = fs::weakly_canonical(dir).u8string();
            g_workspacePath = std::string(u8str.begin(), u8str.end());
        }
        return Value::none();
        }, {"path"});

    regModule(sys_ns, "getWorkspace", { 0 }, [](const std::vector<Value>&) -> Value {
        if (g_workspacePath.empty()) {
            auto u8str = std::filesystem::current_path().u8string();
            return Value(std::string(u8str.begin(), u8str.end()));
        }
        return Value(g_workspacePath);
        }, {});

    regModule(sys_ns, "pwd", { 0 }, [](const std::vector<Value>&) -> Value {
        std::cout << "  Script dir:    " << g_cwd() << std::endl;
        std::string ws = g_workspacePath;
        if (ws.empty()) {
            auto u8str = std::filesystem::current_path().u8string();
            ws = std::string(u8str.begin(), u8str.end());
        }
        std::cout << "  Workspace dir: " << ws << std::endl;
        return Value::none();
        }, {});

    regModule(sys_ns, "cls", { 0 }, [](const std::vector<Value>&) -> Value {
#ifdef _WIN32
        std::system("cls");
#else
        std::system("clear");
#endif
        return Value::none();
        }, {});

    regModule(sys_ns, "run", { 1 }, [](const std::vector<Value>& args) -> Value {
        std::string filepath = args[0].asString();
        std::string resolved = helpers::safeResolvePath(filepath);
        if (!std::filesystem::exists(to_path(resolved))) resolved = helpers::safeResolvePath(filepath + ".jc2");
        if (!std::filesystem::exists(to_path(resolved))) JC2_THROW(IOError, "Cannot open script '" + filepath + "'.");

        std::ifstream file(to_path(resolved));
        if (!file.is_open()) JC2_THROW(IOError, "Cannot read script.");
        std::string code, line;
        while (std::getline(file, line)) code += line + "\n";
        file.close();

        helpers::g_scriptDirStack.push_back(std::filesystem::path(resolved).parent_path().string());
        Value result = Value::none();
        if (helpers::evalCallback) result = helpers::evalCallback(code);
        helpers::g_scriptDirStack.pop_back();

        return result;
        }, {"path"});

    regModule(sys_ns, "compileCode", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "compileCode() expects a string.");
        std::string code = args[0].asString();
        
        jc::Lexer lexer(code, "<compileCode>");
        auto tokens = lexer.tokenize();
        jc::Parser parser(tokens);
        auto ast = parser.parse();
        
        auto mainFn = std::make_shared<CompiledFunction>();
        mainFn->name = "<compiled_code>";
        mainFn->sourceFile = "<compileCode>";
        mainFn->arity = 0;
        mainFn->maxArity = 0;
        mainFn->restName = "";
        
        auto& fns = VM::activeVM->getCompiledFunctions();
        
        // ★ 必须像主编译管线一样先跑 Resolver：IRBuilder 在处理 Call/变量时会解引用
        //   exprSymbols/patternSymbols/deleteSyms 这些旁侧表，传 nullptr 会在含函数调用的
        //   代码上直接访问违例（纯算术表达式恰好不触发，故此前未被发现）。
        Resolver resolver;
        resolver.setKnownConstGlobals(&VM::activeVM->getConstGlobals());
        resolver.resolve(ast.get());
        
        IRGraph fnGraph;
        IRBuilder fnBuilder(&fnGraph, &fns, nullptr, mainFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
        fnBuilder.build(ast.get());
        
        IROptimizer::optimize(&fnGraph);
        RegisterAllocator::allocate(&fnGraph);
        
        for (auto& target : fnBuilder.upvalueTargets) {
            if (target.isLocal && target.localNode) {
                IRNode* localNode = target.localNode;
                int upvalIdx = target.index;
                CompiledFunction* childFn = mainFn.get();
                fnGraph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                    childFn->upvalues[upvalIdx].index = localNode->getResolved()->physicalReg;
                });
            }
        }
        
        mainFn->localCount = Emitter::emit(&fnGraph, mainFn->chunk);
        
        fns.push_back(mainFn);
        int mainFnIdx = static_cast<int>(fns.size()) - 1;
        VM::activeVM->setCompiledFunctions(fns);
        
        ObjClosure* cls = GcHeap::get().allocate<ObjClosure>(
            std::vector<std::string>{}, std::vector<bool>{}, "<compiled_code>", nullptr
        );
        cls->compiledFnIndex = mainFnIdx;
        
        return Value(cls);
        }, {"code"});

    regModule(sys_ns, "compileFile", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "compileFile() expects a string path.");
        std::string filepath = args[0].asString();
        std::string resolved = helpers::safeResolvePath(filepath);
        if (!std::filesystem::exists(to_path(resolved))) resolved = helpers::safeResolvePath(filepath + ".jc2");
        if (!std::filesystem::exists(to_path(resolved))) JC2_THROW(IOError, "Cannot open script '" + filepath + "'.");

        std::ifstream file(to_path(resolved));
        if (!file.is_open()) JC2_THROW(IOError, "Cannot read script.");
        std::string code, line;
        while (std::getline(file, line)) code += line + "\n";
        file.close();

        jc::Lexer lexer(code, resolved);
        auto tokens = lexer.tokenize();
        jc::Parser parser(tokens);
        auto ast = parser.parse();
        
        auto mainFn = std::make_shared<CompiledFunction>();
        mainFn->name = "<compiled_file>";
        mainFn->sourceFile = resolved;
        mainFn->arity = 0;
        mainFn->maxArity = 0;
        mainFn->restName = "";
        
        auto& fns = VM::activeVM->getCompiledFunctions();
        
        // ★ 必须像主编译管线一样先跑 Resolver：IRBuilder 在处理 Call/变量时会解引用
        //   exprSymbols/patternSymbols/deleteSyms 这些旁侧表，传 nullptr 会在含函数调用的
        //   代码上直接访问违例（纯算术表达式恰好不触发，故此前未被发现）。
        Resolver resolver;
        resolver.setKnownConstGlobals(&VM::activeVM->getConstGlobals());
        resolver.resolve(ast.get());
        
        IRGraph fnGraph;
        IRBuilder fnBuilder(&fnGraph, &fns, nullptr, mainFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
        fnBuilder.build(ast.get());
        
        IROptimizer::optimize(&fnGraph);
        RegisterAllocator::allocate(&fnGraph);
        
        for (auto& target : fnBuilder.upvalueTargets) {
            if (target.isLocal && target.localNode) {
                IRNode* localNode = target.localNode;
                int upvalIdx = target.index;
                CompiledFunction* childFn = mainFn.get();
                fnGraph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                    childFn->upvalues[upvalIdx].index = localNode->getResolved()->physicalReg;
                });
            }
        }
        
        mainFn->localCount = Emitter::emit(&fnGraph, mainFn->chunk);
        
        fns.push_back(mainFn);
        int mainFnIdx = static_cast<int>(fns.size()) - 1;
        VM::activeVM->setCompiledFunctions(fns);

        // ★ 核心：使用原生闭包代理，保护相对路径上下文！
        std::string scriptDir = std::filesystem::path(resolved).parent_path().string();
        VM* vm = VM::activeVM;
        
        ObjClosure* proxy = GcHeap::get().allocate<ObjClosure>(
            std::vector<std::string>{}, std::vector<bool>{}, "<compiled_file_proxy>", nullptr
        );
        
        proxy->nativeFn = std::make_any<NativeCallable>([vm, mainFnIdx, scriptDir](const std::vector<Value>& callArgs) -> Value {
            helpers::g_scriptDirStack.push_back(scriptDir);
            Value result;
            try {
                result = vm->callVMFunction(mainFnIdx, callArgs);
            } catch (...) {
                helpers::g_scriptDirStack.pop_back();
                throw;
            }
            helpers::g_scriptDirStack.pop_back();
            return result;
        });
        
        return Value(proxy);
        }, {"path"});

    regModule(sys_ns, "breakpoint", { 0 }, [](const std::vector<Value>&) -> Value {
        if (VM::activeVM) {
            VM::activeVM->triggerDebugger();
        }
        return Value::none();
        }, {});
    // 做个兼容别名
    regModule(sys_ns, "debugger", { 0 }, [](const std::vector<Value>&) -> Value {
        if (VM::activeVM) {
            VM::activeVM->triggerDebugger();
        }
        return Value::none();
        }, {});

    regModule(sys_ns, "disassemble", { 1, 2 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isFunctionClosure()) {
            JC2_THROW(TypeError, "disassemble() expects a function.");
        }
        auto cl = args[0].asFunction();
        if (args.size() > 1 && !args[1].isUninit() && !args[1].isBool()) JC2_THROW(TypeError, "verbose must be a bool.");
        bool verbose = args.size() > 1 && args[1].isBool() && args[1].asBool();
        if (cl->compiledFnIndex >= 0) {
            if (VM::activeVM) {
                auto fns = VM::activeVM->getCompiledFunctions();
                if (cl->compiledFnIndex < static_cast<int>(fns.size())) {
                    auto fn = fns[cl->compiledFnIndex];
                    fn->chunk.disassemble(fn->name.empty() ? "Function" : fn->name, verbose);
                } else {
                    std::cout << "Invalid compiled function index." << std::endl;
                }
            }
        } else {
            std::cout << "Cannot disassemble native function: " << cl->rawBody << std::endl;
        }
        return Value::none();
        }, {"f", "verbose"});
    regModule(sys_ns, "disasm", { 1, 2 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isFunctionClosure()) {
            JC2_THROW(TypeError, "disassemble() expects a function.");
        }
        auto cl = args[0].asFunction();
        if (args.size() > 1 && !args[1].isUninit() && !args[1].isBool()) JC2_THROW(TypeError, "verbose must be a bool.");
        bool verbose = args.size() > 1 && args[1].isBool() && args[1].asBool();
        if (cl->compiledFnIndex >= 0) {
            if (VM::activeVM) {
                auto fns = VM::activeVM->getCompiledFunctions();
                if (cl->compiledFnIndex < static_cast<int>(fns.size())) {
                    auto fn = fns[cl->compiledFnIndex];
                    fn->chunk.disassemble(fn->name.empty() ? "Function" : fn->name, verbose);
                } else {
                    std::cout << "Invalid compiled function index." << std::endl;
                }
            }
        } else {
            std::cout << "Cannot disassemble native function: " << cl->rawBody << std::endl;
        }
        return Value::none();
        }, {"f", "verbose"});
}

// =================================================================
// [Phase 3] 类型与字符串谓词函数
// =================================================================

}  // namespace jc

