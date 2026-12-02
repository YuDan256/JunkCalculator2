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
// [Phase 2] 错误处理 (pcall, isError, assert)
// =================================================================
void BuiltinRegistry::registerErrorHandling() {

    regDefault("assert", {"cond_or_name", "msg_or_got", "expected"}, 2, [](const std::vector<Value>& args) -> Value {
        if (args[2].isUninit()) {
            if (args[1].isUninit()) {
                if (!args[0].truthy()) JC2_THROW(RuntimeError, "Assertion Failed.");
                return Value(true);
            }
            if (!args[0].truthy()) {
                std::string msg = "Assertion Failed";
                if (args[1].isString())
                    msg += ": " + args[1].asString();
                else { std::ostringstream oss; oss << args[1]; msg += ": " + oss.str(); }
                JC2_THROW(RuntimeError, msg);
            }
            return Value(true);
        }
        // assert(name, got, expected)
        std::string name;
        if (args[0].isString()) name = args[0].asString();
        else { std::ostringstream oss; oss << args[0]; name = oss.str(); }
        Value got = args[1], expected = args[2];

        if (!Value::equals(got, expected)) {
            std::ostringstream oss;
            oss << "Assertion Failed: [" << name << "]\n"
                << "       Expected: " << expected << "\n"
                << "       Got:      " << got;
            JC2_THROW(RuntimeError, oss.str());
        }
        return Value(true);
        });
}

}  // namespace jc
