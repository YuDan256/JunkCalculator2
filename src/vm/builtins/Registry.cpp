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

// 替代 Evaluator 中的路径状态
std::string g_workspacePath = "";
// 获取当前路径
std::string g_cwd() {
    if (!helpers::g_scriptDirStack.empty()) return helpers::g_scriptDirStack.back();
    auto u8str = std::filesystem::current_path().u8string();
    return std::string(u8str.begin(), u8str.end());
}

std::pair<bool, Value> invokeNativeDunder(ObjInstance* inst, const char* methodName, const std::vector<Value>& args) {
    if (!VM::activeVM) return {false, Value::none()};
    Value self(inst);
    auto [method, owner] = VM::activeVM->findDunder(self, std::string(methodName));
    if (!method || method->isBytecode()) return {false, Value::none()};
    return {true, VM::activeVM->callDunder(self, method, owner, args)};
}

std::pair<bool, Value> invokeDunder(ObjInstance* inst, const char* methodName, const std::vector<Value>& args) {
    ObjClosure* method = nullptr;
    ObjClass* ownerClass = nullptr;
    ObjClass* c = inst->classDef;
    std::string sname(methodName);
    // ★ dunder 只在类域解析（docs/OOP_MODEL_DESIGN.md §2.1）：先看本类模板，再沿父类链
    while (c) {
        const PropertyDescriptor* pdesc = c->ownMember(sname);
        if (pdesc && !pdesc->is_static && pdesc->val.isFunctionClosure()) {
            method = pdesc->val.asFunction();
            ownerClass = c;
            break;
        }
        c = c->parent;
    }
    if (!method) return {false, Value::none()};

    if (method->isNative() && !method->isBytecode()) {
        helpers::nativeSelfStack.push_back(Value(inst));
        helpers::nativeClassStack.push_back(Value(ownerClass));
        Value result;
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            result = fn(args);
        }
        catch (...) {
            helpers::nativeSelfStack.pop_back(); helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back(); helpers::nativeClassStack.pop_back();
        return {true, result};
    }
    else if (method->isBytecode()) {
        // Native/builtin boundary: this is the one place where C++ code
        // must wait for a script dunder; route it through the same
        // Invocation frame as VM call sites.
        return {true, VM::activeVM->callDunder(Value(inst), method, ownerClass, args)};
    }
    return {false, Value::none()};
}

ObjClosure* BuiltinRegistry::regMethod(ObjClass* proto, const std::string& name, std::vector<std::string> paramNames, NativeCallable fn, int defaultCount, std::string restName, std::vector<std::string> kwargNames, std::string kwargsName, int kwargDefaultCount, std::vector<std::string> kwargDefaultValueTexts, std::vector<TypeSig> paramTypes, TypeSig returnType) {
    if (!proto) return nullptr;
    auto closure = GcHeap::get().allocate<ObjClosure>(paramNames, std::vector<bool>(paramNames.size(), false), name, nullptr, restName);
    closure->nativeFn = std::make_any<NativeCallable>(fn);
    closure->kwargNames = std::move(kwargNames);
    closure->kwargsName = std::move(kwargsName);
    closure->setKwargDefaultsFromCount(kwargDefaultCount);
    closure->kwargDefaultValueTexts = std::move(kwargDefaultValueTexts);
    closure->padOptionals = true;   // 原型方法：未传的尾部可选形参按 uninit 补位
    for (int i = 0; i < defaultCount; ++i) {
        closure->defaultValues.push_back(Value::uninit());
    }
    proto->properties[name] = {Value(closure), false, false};
    std::string key = (proto->name.empty() ? "" : proto->name + ".") + name;
    builtinParamTypes[key] = std::move(paramTypes);
    builtinReturnType[key] = std::move(returnType);
    return closure;
}

ObjClosure* BuiltinRegistry::regModule(ObjNamespace* ns, const std::string& name, std::set<int> arity, NativeCallable fn, std::vector<std::string> paramNames, std::string restName, std::vector<std::string> kwargNames, std::string kwargsName, int kwargDefaultCount, std::vector<std::string> kwargDefaultValueTexts, std::vector<TypeSig> paramTypes, TypeSig returnType) {
    if (!ns) return nullptr;
    auto closure = GcHeap::get().allocate<ObjClosure>(paramNames, std::vector<bool>(paramNames.size(), false), name, nullptr, restName);
    closure->nativeFn = std::make_any<NativeCallable>(fn);
    closure->kwargNames = std::move(kwargNames);
    closure->kwargsName = std::move(kwargsName);
    closure->setKwargDefaultsFromCount(kwargDefaultCount);
    closure->kwargDefaultValueTexts = std::move(kwargDefaultValueTexts);
    if (!arity.empty()) {
        int minA = *arity.begin();
        int maxA = *arity.rbegin();
        if (paramNames.empty()) {
            for (int j = 0; j < maxA; ++j) {
                closure->paramNames.push_back("_" + std::to_string(j));
                closure->isRef.push_back(false);
            }
        }
        for (int j = minA; j < maxA; ++j) {
            closure->defaultValues.push_back(Value::uninit());
        }
    }
    ns->setField(name, Value(closure));
    std::string key = (ns->name.empty() ? "" : ns->name + ".") + name;
    builtinParamTypes[key] = std::move(paramTypes);
    builtinReturnType[key] = std::move(returnType);
    return closure;
}

void BuiltinRegistry::regModuleDefault(ObjNamespace* ns, const std::string& name, std::vector<std::string> paramNames, int defaultCount, NativeCallable fn, std::string restName, std::vector<std::string> kwargNames, std::string kwargsName, int kwargDefaultCount, std::vector<std::string> kwargDefaultValueTexts, std::vector<TypeSig> paramTypes, TypeSig returnType) {
    std::set<int> arity;
    int minA = static_cast<int>(paramNames.size()) - defaultCount;
    for (int a = minA; a <= static_cast<int>(paramNames.size()); ++a) arity.insert(a);
    ObjClosure* closure = regModule(ns, name, std::move(arity), std::move(fn), std::move(paramNames), std::move(restName),
        std::move(kwargNames), std::move(kwargsName), kwargDefaultCount,
        std::move(kwargDefaultValueTexts), std::move(paramTypes), std::move(returnType));
    if (closure) closure->padOptionals = defaultCount > 0;
}

// ★ 数学常量归属 math 命名空间：math.PI / math.E / math.i / math.I
// 原因：`i` 作为裸全局是高频循环变量名（`for (i in ...)`），顶层循环会把它静默覆写，
// 导致 i*i 不再是 -1；`PI`/`E` 虽撞名概率低，但常量本就该与数学函数同域。
// 值本身通过 setField 存入命名空间对象，重置走同一个入口，避免两处各写一份数值。
void BuiltinRegistry::populateMathConstants() {
    if (!math_ns) return;
    math_ns->setField("PI", Value(3.14159265358979323846));
    math_ns->setField("E", Value(2.71828182845904523536));
    regModule(math_ns, "i", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(Complex(0.0, 1.0));
        }, {});
    math_ns->setField("I", Value(Complex(0.0, 1.0)));
}
void BuiltinRegistry::registerAll() {
    sys_ns = GcHeap::get().allocate<ObjNamespace>(); sys_ns->name = "sys";
    cas_ns = GcHeap::get().allocate<ObjNamespace>(); cas_ns->name = "cas";
    math_ns = GcHeap::get().allocate<ObjNamespace>(); math_ns->name = "math";
    random_ns = GcHeap::get().allocate<ObjNamespace>(); random_ns->name = "random";
    ast_ns = GcHeap::get().allocate<ObjNamespace>(); ast_ns->name = "ast";

    if (VM::activeVM) {
        VM::activeVM->injectModule("sys", Value(sys_ns));
        VM::activeVM->injectModule("cas", Value(cas_ns));
        VM::activeVM->injectModule("math", Value(math_ns));
        VM::activeVM->injectModule("random", Value(random_ns));
        VM::activeVM->injectModule("ast", Value(ast_ns));
    }

    registerMath();
    registerComplex();
    registerFraction();
    registerPolySolver();
    registerMatrixOps();
    registerDecompositions();
    registerLinearSolvers();
    registerVectors();
    registerNumberTheory();
    registerStatistics();
    registerRandom();
    registerSystemUtils();
    registerControlFlow();
    registerStringFunctions();
    registerArrayFunctions();
    registerDictFunctions();
    registerListConversion();
    registerIntrospection();
    registerFormatType();
    registerHigherOrder();
    registerCalculus();
    registerCAS();
    registerErrorHandling();
    registerSystemShell();
    registerTypeChecks();
    registerSetFunctions();
    registerPredefinedClasses();
    populateMathConstants();

    if (VM::activeVM) {
        Value baseCls = VM::activeVM->getBuiltinValue("BaseNum");
        if (!baseCls.isNone()) math_ns->setField("BaseNum", baseCls);
    }

    GcHeap::get().isInitializing = false;
}

// =================================================================
// [1] 基础数学函数
// =================================================================

}  // namespace jc
