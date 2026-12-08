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

void BuiltinRegistry::registerStringFunctions() {
    reg("str", { 1 }, [](const std::vector<Value>& args) -> Value {

        if (args[0].isString()) return args[0];
        return Value(args[0].toString());
        }, {"x"}, "", {}, "", 0, {}, {}, TypeSig::bt(BuiltinType::STRING));
    regDefault("repr", {"x", "elems", "rows", "cols", "nodes"}, 4,
        [](const std::vector<Value>& args) -> Value {
            auto readLimit = [](const Value& v, int fallback, const char* name) -> int {
                if (v.isUninit()) return fallback;
                if (!v.isInt32() && !v.isFloat()) {
                    JC2_THROW(TypeError, std::string("repr() ") + name + " must be an integer.");
                }
                int n = static_cast<int>(v.asFloat());
                if (n < 0) JC2_THROW(ValueError, std::string("repr() ") + name + " must be >= 0.");
                return n;
            };
            PrintOptions options;
            options.quoteStrings = true;
            options.useRepr = true;
            options.elems = readLimit(args[1], options.elems, "elems");
            options.rows = readLimit(args[2], options.rows, "rows");
            options.cols = readLimit(args[3], options.cols, "cols");
            options.nodes = readLimit(args[4], options.nodes, "nodes");
            std::ostringstream oss;
            std::vector<const void*> visited;
            PrintBudget budget(options);
            printValue(oss, args[0], options, budget, visited);
            return Value(oss.str());
        }, "", {}, "", 0, {}, {}, TypeSig::bt(BuiltinType::STRING));
    // ★ len 的实现抽成一份：全局 len(x) 与原型方法 .len() 共用，保证两者行为逐字一致。
    auto lenImpl = [](const Value& v) -> Value {
        if (v.isInstance()) {
            return Value::fromInt32(static_cast<int32_t>(v.asInstance()->ownSize()));
        }
        if (v.isString()) return Value::fromInt32(static_cast<int32_t>(v.asObjString()->charLength));
        if (v.isObjType(ObjType::REAL_MATRIX)) { const auto& m = static_cast<ObjRealMatrix*>(v.asObj())->mat; return Value::fromInt32(m.getRows() * m.getCols()); }
        if (v.isObjType(ObjType::COMPLEX_MATRIX)) { const auto& m = static_cast<ObjComplexMatrix*>(v.asObj())->mat; return Value::fromInt32(m.getRows() * m.getCols()); }
        if (v.isObjType(ObjType::DICT)) return Value::fromInt32(static_cast<int32_t>(static_cast<ObjDict*>(v.asObj())->liveSize()));
        if (v.isObjType(ObjType::LIST)) return Value::fromInt32(static_cast<int32_t>(static_cast<ObjList*>(v.asObj())->vec.size()));
        if (v.isObjType(ObjType::SET)) return Value::fromInt32(static_cast<int32_t>(static_cast<ObjSet*>(v.asObj())->liveSize()));
        if (v.isObjType(ObjType::NAMESPACE)) return Value::fromInt32(static_cast<int32_t>(static_cast<ObjNamespace*>(v.asObj())->fields.size()));
        if (v.isBigInt()) return Value::fromInt32(static_cast<int32_t>(static_cast<ObjBigInt*>(v.asObj())->num.digitCount()));
        if (v.isInt32()) return Value::fromInt32(v.asInt32() == 0 ? 0 : static_cast<int32_t>(std::to_string(v.asInt32()).size() - (v.asInt32() < 0 ? 1 : 0)));
        JC2_THROW(TypeError, "len() expects a string, vector, matrix, dict, list, set, namespace, or integer.");
    };
    reg("len", { 1 }, [lenImpl](const std::vector<Value>& args) -> Value { return lenImpl(args[0]); }, {"x"});

    // ★ .len()：给五个原生原型各补一个 0 参方法，行为与全局 len(x) 完全一致。
    // 动机（docs/OOP_MODEL_DESIGN.md §六 第 1 步）：接收者不再被隐式填进实参位之后，
    // `L.len()` 这类"点号调用全局函数"的写法必须由原型成员承接，否则会退化成
    // "len() 缺参数"。矩阵/集合的 len(M)/len(S) 同样保留。
    auto lenMethod = [lenImpl](const std::vector<Value>&) -> Value {
        return lenImpl(helpers::nativeSelfStack.back());
    };
    regMethod(VM::activeVM->listProto, "len", {}, lenMethod);
    regMethod(VM::activeVM->dictProto, "len", {}, lenMethod);
    regMethod(VM::activeVM->setProto, "len", {}, lenMethod);
    regMethod(VM::activeVM->stringProto, "len", {}, lenMethod);
    regMethod(VM::activeVM->matrixProto, "len", {}, lenMethod);

    reg("eval", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString())
            JC2_THROW(TypeError, "eval() expects a string.");
        if (!helpers::evalCallback)
            JC2_THROW(RuntimeError, "eval() not available in this context.");
        return helpers::evalCallback(args[0].asString());
        }, {"expr"});

    auto substrFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "substr() expects a string."); ObjString* objStr = self.asObjString(); const std::string& s = objStr->str; int n=static_cast<int>(objStr->charLength); int start=static_cast<int>(std::round(args[0].asFloat())); if (start<0) start=n+start; if (start<0||start>n) JC2_THROW(RuntimeError, "substr() start index out of range."); if (args[1].isUninit()) return Value(utf8::substring(s, start, n - start, objStr->isAscii)); int length=static_cast<int>(std::round(args[1].asFloat())); if (length<0) JC2_THROW(RuntimeError, "substr() length must be non-negative."); return Value(utf8::substring(s, start, length, objStr->isAscii)); };
    regMethod(VM::activeVM->stringProto, "substr", {"start", "length"}, substrFn, 1);

    auto charAtFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "charAt() expects a string."); ObjString* objStr = self.asObjString(); const std::string& s = objStr->str; int n=static_cast<int>(objStr->charLength); int idx=static_cast<int>(std::round(args[0].asFloat())); if (idx<0) idx=n+idx; if (idx<0||idx>=n) JC2_THROW(RuntimeError, "charAt() index out of range."); return Value(utf8::substring(s, idx, 1, objStr->isAscii)); };
    regMethod(VM::activeVM->stringProto, "charAt", {"i"}, charAtFn);

    auto upperFn = [](const std::vector<Value>&) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "upper() expects a string."); std::string s = self.asString(); std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) -> char { return static_cast<char>(std::toupper(c)); }); return Value(s); };
    regMethod(VM::activeVM->stringProto, "upper", {}, upperFn);

    auto lowerFn = [](const std::vector<Value>&) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "lower() expects a string."); std::string s = self.asString(); std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) -> char { return static_cast<char>(std::tolower(c)); }); return Value(s); };
    regMethod(VM::activeVM->stringProto, "lower", {}, lowerFn);

    // Text predicates are string methods; they are not global builtins.
    auto isalphaFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "isalpha() expects a string.");
        const std::string& s = self.asString();
        if (s.empty()) return Value(false);
        for (char c : s) if (!std::isalpha(static_cast<unsigned char>(c))) return Value(false);
        return Value(true);
    };
    regMethod(VM::activeVM->stringProto, "isalpha", {}, isalphaFn);
    auto isdigitFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "isdigit() expects a string.");
        const std::string& s = self.asString();
        if (s.empty()) return Value(false);
        for (char c : s) if (!std::isdigit(static_cast<unsigned char>(c))) return Value(false);
        return Value(true);
    };
    regMethod(VM::activeVM->stringProto, "isdigit", {}, isdigitFn);
    auto isalnumFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "isalnum() expects a string.");
        const std::string& s = self.asString();
        if (s.empty()) return Value(false);
        for (char c : s) if (!std::isalnum(static_cast<unsigned char>(c))) return Value(false);
        return Value(true);
    };
    regMethod(VM::activeVM->stringProto, "isalnum", {}, isalnumFn);
    auto isspaceFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "isspace() expects a string.");
        const std::string& s = self.asString();
        if (s.empty()) return Value(false);
        for (char c : s) if (!std::isspace(static_cast<unsigned char>(c))) return Value(false);
        return Value(true);
    };
    regMethod(VM::activeVM->stringProto, "isspace", {}, isspaceFn);
    auto isupperFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "isupper() expects a string.");
        const std::string& s = self.asString();
        if (s.empty()) return Value(false);
        for (char c : s) if (std::isalpha(static_cast<unsigned char>(c)) && !std::isupper(static_cast<unsigned char>(c))) return Value(false);
        return Value(true);
    };
    regMethod(VM::activeVM->stringProto, "isupper", {}, isupperFn);
    auto islowerFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "islower() expects a string.");
        const std::string& s = self.asString();
        if (s.empty()) return Value(false);
        for (char c : s) if (std::isalpha(static_cast<unsigned char>(c)) && !std::islower(static_cast<unsigned char>(c))) return Value(false);
        return Value(true);
    };
    regMethod(VM::activeVM->stringProto, "islower", {}, islowerFn);

    auto trimFn = [](const std::vector<Value>&) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "trim() expects a string."); std::string s = self.asString(); size_t a=s.find_first_not_of(" \t\r\n"); size_t b=s.find_last_not_of(" \t\r\n"); if (a==std::string::npos) return Value(std::string("")); return Value(s.substr(a, b-a+1)); };
    regMethod(VM::activeVM->stringProto, "trim", {}, trimFn);

    auto findFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()||!args[0].isString()) JC2_THROW(TypeError, "find() expects a string."); ObjString* objStr = self.asObjString(); const std::string& s=objStr->str; const std::string& sub=args[0].asString(); size_t startChar=0; if (!args[1].isUninit()) startChar=static_cast<size_t>(std::round(args[1].asFloat())); size_t startByte = utf8::byteOffset(s, startChar, objStr->isAscii); if (startByte == std::string::npos) return Value::fromInt32(-1); size_t pos=s.find(sub, startByte); return pos==std::string::npos ? Value::fromInt32(-1) : Value::fromInt32(static_cast<int32_t>(utf8::charIndex(s, pos, objStr->isAscii))); };
    regMethod(VM::activeVM->stringProto, "find", {"sub", "pos"}, findFn, 1);

    auto containsFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()||!args[0].isString()) JC2_THROW(TypeError, "contains() expects a string."); return Value(self.asString().find(args[0].asString())!=std::string::npos); };
    regMethod(VM::activeVM->stringProto, "contains", {"sub"}, containsFn);

    auto replaceFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()||!args[0].isString()||!args[1].isString()) JC2_THROW(TypeError, "replace() expects two strings."); const std::string& s=self.asString(); const std::string& from=args[0].asString(); const std::string& to=args[1].asString(); if (from.empty()) return Value(s); std::string result; result.reserve(s.size()); size_t start=0, pos; while ((pos=s.find(from, start))!=std::string::npos) { result.append(s, start, pos-start); result.append(to); start=pos+from.size(); } result.append(s, start, std::string::npos); return Value(std::move(result)); };
    regMethod(VM::activeVM->stringProto, "replace", {"old", "new"}, replaceFn);

    auto repeatFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "repeat() expects a string."); const std::string& s = self.asString(); int n=static_cast<int>(std::round(args[0].asFloat())); if (n<0) JC2_THROW(RuntimeError, "repeat() count must be non-negative."); std::string result; result.reserve(s.size()*n); for (int i=0;i<n;++i) result+=s; return Value(result); };
    regMethod(VM::activeVM->stringProto, "repeat", {"n"}, repeatFn);

    reg("concat", {}, [](const std::vector<Value>& args) -> Value {
        // ★ 统一调用约定：args = [rest_list]
        const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
        bool allStrings = true;
        size_t totalLen = 0;
        for (const auto& a : items) {
            if (!a.isString()) { allStrings = false; break; }
            totalLen += a.asString().size();
        }
        if (allStrings) {
            std::string result;
            result.reserve(totalLen);
            for (const auto& a : items) result.append(a.asString());
            return Value(result);
        }
        std::ostringstream oss;
        for (const auto& a : items) oss << a;
        return Value(oss.str());
    }, {}, "args");

    auto startsWithFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()||!args[0].isString()) JC2_THROW(TypeError, "startsWith() expects a string."); const std::string& s=self.asString(); const std::string& prefix=args[0].asString(); return Value(s.size()>=prefix.size()&&s.compare(0,prefix.size(),prefix)==0); };
    regMethod(VM::activeVM->stringProto, "startsWith", {"prefix"}, startsWithFn);

    auto endsWithFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()||!args[0].isString()) JC2_THROW(TypeError, "endsWith() expects a string."); const std::string& s=self.asString(); const std::string& suffix=args[0].asString(); return Value(s.size()>=suffix.size()&&s.compare(s.size()-suffix.size(),suffix.size(),suffix)==0); };
    regMethod(VM::activeVM->stringProto, "endsWith", {"suffix"}, endsWithFn);

    auto splitFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()||!args[0].isString()) JC2_THROW(TypeError, "split() expects a string."); const std::string& s=self.asString(); const std::string& delim=args[0].asString(); if (delim.empty()) JC2_THROW(RuntimeError, "split() delimiter cannot be empty."); ObjList* result = GcHeap::get().allocate<ObjList>(); GcObjGuard guard(result); size_t start=0,pos; while ((pos=s.find(delim,start))!=std::string::npos) { result->vec.push_back(Value(s.substr(start,pos-start))); start=pos+delim.size(); } result->vec.push_back(Value(s.substr(start))); return Value(result); };
    regMethod(VM::activeVM->stringProto, "split", {"delim"}, splitFn);

    auto ordFn = [](const std::vector<Value>&) -> Value { Value self = helpers::nativeSelfStack.back(); if (!self.isString()) JC2_THROW(TypeError, "ord() expects a string."); const std::string& s=self.asString(); if (s.empty()) JC2_THROW(RuntimeError, "ord() requires a non-empty string."); return Value::fromInt32(utf8::codepoint(s, 0)); };
    regMethod(VM::activeVM->stringProto, "ord", {}, ordFn);
    reg("ord", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "ord() expects a string.");
        const std::string& s = args[0].asString();
        if (s.empty()) JC2_THROW(RuntimeError, "ord() requires a non-empty string.");
        return Value::fromInt32(utf8::codepoint(s, 0));
    }, {"s"});

    reg("chr", { 1 }, [](const std::vector<Value>& args) -> Value { int code=static_cast<int>(std::round(args[0].asFloat())); if (code<0||code>0x10FFFF) JC2_THROW(RuntimeError, "chr() code out of Unicode range."); return Value(utf8::fromCodepoint(code)); }, {"code"});

    auto parseNumString = [](const std::string& s) -> Value {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) JC2_THROW(MathError, "Cannot parse empty string as number.");
        size_t b = s.find_last_not_of(" \t\r\n");
        std::string trimmed = s.substr(a, b - a + 1);
        bool floatSyntax = trimmed.find('.') != std::string::npos ||
                           trimmed.find('e') != std::string::npos ||
                           trimmed.find('E') != std::string::npos;
        if (!floatSyntax) {
            size_t i = 0;
            if (i < trimmed.size() && (trimmed[i] == '+' || trimmed[i] == '-')) i++;
            if (i == trimmed.size()) JC2_THROW(MathError, "Cannot parse '" + trimmed + "' as a number.");
            for (; i < trimmed.size(); ++i) {
                if (trimmed[i] < '0' || trimmed[i] > '9') {
                    JC2_THROW(MathError, "Cannot parse '" + trimmed + "' as a number.");
                }
            }
            try {
                return Value(BigInt(trimmed));
            } catch (...) {
                JC2_THROW(MathError, "Cannot parse '" + trimmed + "' as a number.");
            }
        }
        try {
            size_t consumed = 0;
            double d = std::stod(trimmed, &consumed);
            if (consumed != trimmed.size()) {
                JC2_THROW(MathError, "Cannot parse '" + trimmed + "' as a number.");
            }
            return Value(d);
        } catch (...) {
            JC2_THROW(MathError, "Cannot parse '" + trimmed + "' as a number.");
        }
    };

    auto parseNumFn = [parseNumString](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isString()) JC2_THROW(TypeError, "parseNum() expects a string.");
        return parseNumString(self.asString());
    };
    regMethod(VM::activeVM->stringProto, "parseNum", {}, parseNumFn);
    reg("parseNum", { 1 }, [parseNumString](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "parseNum() expects a string.");
        return parseNumString(args[0].asString());
    }, {"s"});
}

// =================================================================
// [17] 数组引擎
// =================================================================

void BuiltinRegistry::registerFormatType() {
    reg("format", {}, [](const std::vector<Value>& args) -> Value {
        // ★ 统一调用约定：args = [fmt, rest_list]
        if (args.size() < 2) JC2_THROW(RuntimeError, "format() expects at least 1 argument.");
        if (!args[0].isString()) JC2_THROW(TypeError, "format() first argument must be a format string.");
        const std::vector<Value>& rest = static_cast<ObjList*>(args[1].asObj())->vec;
        ObjList* paList = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(paList);
        paList->vec = rest;
        std::vector<Value>& pa = paList->vec;
        std::string fmt = args[0].asString(); std::string result; size_t argIdx = 0;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}') { if (argIdx >= pa.size()) JC2_THROW(RuntimeError, "format() too few arguments."); std::ostringstream oss; oss << pa[argIdx++]; result += oss.str(); i += 1; }
            else if (fmt[i] == '{' && i + 2 < fmt.size() && fmt[i + 1] == ':' && fmt[i + 2] == ':') { size_t close = fmt.find('}', i); if (close == std::string::npos) JC2_THROW(RuntimeError, "format() unclosed '{'."); std::string spec = fmt.substr(i + 3, close - i - 3); if (argIdx >= pa.size()) JC2_THROW(RuntimeError, "format() too few arguments."); result += applyFormatSpec(pa[argIdx++], spec); i = close; }
            else { result += fmt[i]; }
        }
        return Value(result);
        }, {"fmt"}, "args");

    reg("type", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value v = args[0];
        std::vector<std::variant<BuiltinType, ObjClass*>> newTypes;
        if (v.isType()) {
            newTypes.push_back(BuiltinType::TYPE_DEF);
        } else if (v.isClass()) {
            newTypes.push_back(BuiltinType::CLASS);
        } else if (v.isInstance()) {
            newTypes.push_back(v.asInstance()->classDef);
        } else {
            BuiltinType bt = BuiltinType::ANY;
            if (v.isInt32() || v.isBigInt()) bt = BuiltinType::INT;
            else if (v.isFloat()) bt = BuiltinType::FLOAT;
            else if (v.isString()) bt = BuiltinType::STRING;
            else if (v.isBool()) bt = BuiltinType::BOOL;
            else if (v.isNone()) bt = BuiltinType::NONE_TYPE;
            else if (v.isObjType(ObjType::LIST)) bt = BuiltinType::LIST;
            else if (v.isObjType(ObjType::DICT)) bt = BuiltinType::DICT;
            else if (v.isObjType(ObjType::SET)) bt = BuiltinType::SET;
            else if (v.isObjType(ObjType::FRACTION)) bt = BuiltinType::FRACTION;
            else if (v.isObjType(ObjType::COMPLEX)) bt = BuiltinType::COMPLEX;
            else if (v.isObjType(ObjType::SYMBOLIC)) bt = BuiltinType::SYMBOLIC;
            else if (v.isObjType(ObjType::REAL_MATRIX)) bt = BuiltinType::REALMAT;
            else if (v.isObjType(ObjType::COMPLEX_MATRIX)) bt = BuiltinType::COMPLEXMAT;
            else if (v.isObjType(ObjType::SYM_MATRIX)) bt = BuiltinType::SYMMAT;
            else if (v.isFunctionClosure()) bt = BuiltinType::FUNC;
            else if (v.isObjType(ObjType::NAMESPACE)) bt = BuiltinType::NAMESPACE;
            else if (v.isObjType(ObjType::SLICE)) bt = BuiltinType::SLICE;
            else if (v.isTask() || v.typeName() == "task") bt = BuiltinType::TASK;
            newTypes.push_back(bt);
        }
        return Value(internType(std::move(newTypes)));
        }, {"x"}, "", {}, "", 0, {}, {}, TypeSig::bt(BuiltinType::TYPE_DEF));
}

// =================================================================
// [HOF] 高阶函数（使用通用 callClosure）
// =================================================================


}  // namespace jc

