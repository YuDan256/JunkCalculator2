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

void BuiltinRegistry::registerArrayFunctions() {
    auto expectContainer = [](const std::string& name) -> Value {
        JC2_THROW(TypeError, "" + name + "() expects a List or a Matrix (Real/Complex/String).");
        };

    auto firstFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            if (l->vec.empty()) JC2_THROW(RuntimeError, "first() on empty list.");
            return l->vec[0];
        }
        return expectContainer("first");
    };

    auto taskDoneFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        return Value(state && state->done);
    };
    auto taskFailedFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        return Value(state && state->failed);
    };
    auto taskErrorFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        return (state && state->failed) ? state->error : Value::none();
    };
    auto taskResultFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        return state ? state->result : Value::none();
    };
    auto taskResumeFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value value = (args.empty() || args[0].isUninit()) ? Value::none() : args[0];
        return VM::activeVM->requestTaskResume(static_cast<ObjTask*>(self.asObj()), value);
    };
    auto taskJoinFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return VM::activeVM->requestTaskJoin(static_cast<ObjTask*>(self.asObj()));
    };
    auto taskAliveFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        return Value(state && !state->done && !state->failed && !state->cancelled);
    };
    auto taskCancelFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        VM::activeVM->cancelTask(static_cast<ObjTask*>(self.asObj()));
        return Value::none();
    };
    auto taskNameFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        return Value(state ? state->label : std::string{});
    };
    auto taskStatusFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto* state = static_cast<TaskState*>(static_cast<ObjTask*>(self.asObj())->state);
        if (!state) return Value("UNKNOWN");
        if (state->failed) return Value("FAILED");
        if (state->cancelled) return Value("CANCELLED");
        if (state->done) return Value("DONE");
        if (state->running) return Value("RUNNING");
        if (!state->started) return Value("PENDING");
        return Value("SUSPENDED");
    };
    auto taskIterFn = [](const std::vector<Value>&) -> Value {
        return helpers::nativeSelfStack.back();
    };
    auto taskNextFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value next = VM::activeVM->taskIteratorNext(static_cast<ObjTask*>(self.asObj()));
        if (next.isUninit()) {
            throw ValueException(VM::activeVM->wrapException(
                err::StopIterationClass, "StopIteration", Value("")));
        }
        return next;
    };
    regMethod(VM::activeVM->taskProto, "done", {}, taskDoneFn);
    regMethod(VM::activeVM->taskProto, "failed", {}, taskFailedFn);
    regMethod(VM::activeVM->taskProto, "error", {}, taskErrorFn);
    regMethod(VM::activeVM->taskProto, "result", {}, taskResultFn);
    regMethod(VM::activeVM->taskProto, "resume", {"value"}, taskResumeFn, 1);
    regMethod(VM::activeVM->taskProto, "join", {}, taskJoinFn);
    regMethod(VM::activeVM->taskProto, "isAlive", {}, taskAliveFn);
    regMethod(VM::activeVM->taskProto, "cancel", {}, taskCancelFn);
    regMethod(VM::activeVM->taskProto, "name", {}, taskNameFn);
    regMethod(VM::activeVM->taskProto, "status", {}, taskStatusFn);
    regMethod(VM::activeVM->taskProto, "__iter__", {}, taskIterFn);
    regMethod(VM::activeVM->taskProto, "__next__", {}, taskNextFn);

    regMethod(VM::activeVM->listProto, "first", {}, firstFn);

    auto lastFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            if (l->vec.empty()) JC2_THROW(RuntimeError, "last() on empty list.");
            return l->vec.back();
        }
        return expectContainer("last");
    };
    regMethod(VM::activeVM->listProto, "last", {}, lastFn);

    auto popFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            if (l->vec.empty()) JC2_THROW(RuntimeError, "pop() on empty list.");
            Value val = l->vec.back();
            l->mut().pop_back();
            return val;
        }
        return expectContainer("pop");
    };
    regMethod(VM::activeVM->listProto, "pop", {}, popFn);

    auto shiftFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            if (l->vec.empty()) JC2_THROW(RuntimeError, "shift() on empty list.");
            Value val = l->vec.front();
            l->mut().erase(l->mut().begin());
            return val;
        }
        return expectContainer("shift");
    };
    regMethod(VM::activeVM->listProto, "shift", {}, shiftFn);

    auto pushFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            l->mut().push_back(args[0]);
            return self;
        }
        return expectContainer("push");
    };
    regMethod(VM::activeVM->listProto, "push", {"val"}, pushFn);
    regMethod(VM::activeVM->listProto, "append", {"val"}, pushFn);

    auto prependFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            l->mut().insert(l->mut().begin(), args[0]);
            return self;
        }
        return expectContainer("prepend");
    };
    regMethod(VM::activeVM->listProto, "prepend", {"val"}, prependFn);

    auto insertFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int idx = static_cast<int>(std::round(args[0].asFloat()));
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            int i = idx < 0 ? static_cast<int>(l->vec.size()) + idx : idx;
            if (i < 0 || i > static_cast<int>(l->vec.size())) JC2_THROW(RuntimeError, "insert() index " + std::to_string(idx) + " out of range (size " + std::to_string(l->vec.size()) + ").");
            l->mut().insert(l->mut().begin() + i, args[1]);
            return self;
        }
        return expectContainer("insert");
    };
    regMethod(VM::activeVM->listProto, "insert", {"idx", "val"}, insertFn);

    auto eraseFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int idx = static_cast<int>(std::round(args[0].asFloat()));
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            int i = idx < 0 ? static_cast<int>(l->vec.size()) + idx : idx;
            if (i < 0 || i >= static_cast<int>(l->vec.size())) JC2_THROW(RuntimeError, "erase() index " + std::to_string(idx) + " out of range (size " + std::to_string(l->vec.size()) + ").");
            l->mut().erase(l->mut().begin() + i);
            return self;
        }
        return expectContainer("erase");
    };
    regMethod(VM::activeVM->listProto, "erase", {"idx"}, eraseFn);

    auto removeValueFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::LIST)) return expectContainer("remove");
        auto l = static_cast<ObjList*>(self.asObj());
        for (size_t i = 0; i < l->vec.size(); ++i) {
            if (Value::equals(l->vec[i], args[0])) {
                l->mut().erase(l->mut().begin() + static_cast<std::ptrdiff_t>(i));
                return self;
            }
        }
        JC2_THROW(RuntimeError, "remove() value not found.");
    };
    VM::activeVM->registerListScanOperation(regMethod(VM::activeVM->listProto, "remove", {"value"}, removeValueFn), 3);

    auto hasValueFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::LIST)) return expectContainer("has");
        auto l = static_cast<ObjList*>(self.asObj());
        for (const auto& e : l->vec) if (Value::equals(e, args[0])) return Value(true);
        return Value(false);
    };
    VM::activeVM->registerListScanOperation(regMethod(VM::activeVM->listProto, "has", {"value"}, hasValueFn), 0);

    auto clearListFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::LIST)) return expectContainer("clear");
        static_cast<ObjList*>(self.asObj())->clear();
        return self;
    };
    regMethod(VM::activeVM->listProto, "clear", {}, clearListFn);

    auto sliceFn = [expectContainer](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto getBounds = [&](int n, int& start, int& end) {
            start = static_cast<int>(std::round(args[0].asFloat()));
            if (start < 0) start = n + start;
            start = std::max(0, std::min(start, n));
            end = n;
            if (!args[1].isUninit()) {
                end = static_cast<int>(std::round(args[1].asFloat()));
                if (end < 0) end = n + end;
                end = std::max(0, std::min(end, n));
            }
        };

        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            int start, end; getBounds(static_cast<int>(l->vec.size()), start, end);
            ObjList* result = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(result);
            for (int i = start; i < end; ++i) result->vec.push_back(l->vec[i]);
            return Value(result);
        }
        return expectContainer("slice");
    };
    regMethod(VM::activeVM->listProto, "slice", {"start", "end"}, sliceFn, 1);

    // ★ reverse / reversed：reverse 只作用于可变容器（list），原地反转并返回自身；
    //   reversed 一律返回副本（string 仍是字符串，list 是新 list）。
    auto reversedFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isString()) {
            ObjString* objStr = self.asObjString();
            if (objStr->isAscii) {
                std::string s = objStr->str;
                std::reverse(s.begin(), s.end());
                return Value(s);
            }
            std::string s = objStr->str;
            std::string res;
            size_t len = objStr->charLength;
            for (size_t i = 0; i < len; ++i) {
                res += utf8::substring(s, len - 1 - i, 1, false);
            }
            return Value(res);
        } else if (self.isObjType(ObjType::LIST)) {
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            L->vec = static_cast<ObjList*>(self.asObj())->vec;
            std::reverse(L->vec.begin(), L->vec.end());
            return Value(L);
        }
        return expectContainer("reversed");
    };
    regMethod(VM::activeVM->listProto, "reversed", {}, reversedFn);
    regMethod(VM::activeVM->stringProto, "reversed", {}, reversedFn);

    // ★ reverse：仅 list 可变。原地反转，返回同一个 list。
    auto reverseInPlaceFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::LIST)) JC2_THROW(TypeError, "reverse() is only available on lists; use reversed() for a copy.");
        ObjList* L = static_cast<ObjList*>(self.asObj());
        L->checkModify();
        std::reverse(L->vec.begin(), L->vec.end());
        return self;
    };
    regMethod(VM::activeVM->listProto, "reverse", {}, reverseInPlaceFn);

    auto flattenFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            ObjList* result = GcHeap::get().allocate<ObjList>();
            std::function<void(ObjList*)> flattenList = [&](ObjList* L) {
                for (const auto& e : L->vec) {
                    if (e.isObjType(ObjType::LIST)) flattenList(static_cast<ObjList*>(e.asObj()));
                    else result->vec.push_back(e);
                }
            };
            flattenList(static_cast<ObjList*>(self.asObj()));
            return Value(result);
        }
        return expectContainer("flatten");
    };
    regMethod(VM::activeVM->listProto, "flatten", {}, flattenFn);

    auto uniqueFn = [expectContainer](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            ObjList* result = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(result);
            for (const auto& e : static_cast<ObjList*>(self.asObj())->vec) {
                bool found = false;
                for (const auto& r : result->vec) {
                    if (Value::equals(e, r)) { found = true; break; }
                }
                if (!found) result->vec.push_back(e);
            }
            return Value(result);
        }
        return expectContainer("unique");
    };
    VM::activeVM->registerListUniqueOperation(regMethod(VM::activeVM->listProto, "unique", {}, uniqueFn));

    auto indexOfFn = [expectContainer, this](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::STRING)) {
            if (!args[0].isString()) return Value::fromInt32(-1);
            ObjString* obj = static_cast<ObjString*>(self.asObj());
            const std::string& haystack = obj->str;
            const std::string& needle = args[0].asString();
            size_t bytePos = haystack.find(needle);
            if (bytePos == std::string::npos) return Value::fromInt32(-1);
            if (obj->isAscii) return Value::fromInt32(static_cast<int32_t>(bytePos));
            // Convert a UTF-8 byte offset to a code-point index without
            // constructing one Value per character.
            int32_t charPos = 0;
            for (size_t i = 0; i < bytePos; ++i) {
                if ((static_cast<unsigned char>(haystack[i]) & 0xC0) != 0x80) ++charPos;
            }
            return Value::fromInt32(charPos);
        }
        int idx = 0;
        int foundIdx = -1;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            if (Value::equals(nextVal, args[0])) {
                foundIdx = idx;
                return false; // break
            }
            idx++;
            return true;
        })) {
            return Value::fromInt32(foundIdx);
        }
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            for (size_t i = 0; i < l->vec.size(); ++i) {
                if (Value::equals(l->vec[i], args[0])) return Value::fromInt32(static_cast<int32_t>(i));
            }
            return Value::fromInt32(-1);
        }
        return expectContainer("indexOf");
    };
    VM::activeVM->registerListScanOperation(regMethod(VM::activeVM->listProto, "indexOf", {"val"}, indexOfFn), 1);
    regMethod(VM::activeVM->stringProto, "indexOf", {"val"}, indexOfFn);

    auto countFn = [expectContainer, this](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::STRING) && args[0].isString()) {
            const std::string& haystack = static_cast<ObjString*>(self.asObj())->str;
            const std::string& needle = args[0].asString();
            if (needle.empty()) return Value::fromInt32(0);
            int32_t found = 0;
            size_t pos = 0;
            while ((pos = haystack.find(needle, pos)) != std::string::npos) {
                ++found;
                pos += needle.size();
            }
            return Value::fromInt32(found);
        }
        int c = 0;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            if (Value::equals(nextVal, args[0])) c++;
            return true;
        })) {
            return Value::fromInt32(c);
        }
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            int countVal = 0;
            for (const auto& e : l->vec) { if (Value::equals(e, args[0])) countVal++; }
            return Value::fromInt32(countVal);
        }
        return expectContainer("count");
    };
    VM::activeVM->registerListScanOperation(regMethod(VM::activeVM->listProto, "count", {"val"}, countFn), 2);
    regMethod(VM::activeVM->stringProto, "count", {"val"}, countFn);

    auto joinFn = [expectContainer, this](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "delimiter must be a string.");
        const std::string& delim = args[0].asString();
        Value self = helpers::nativeSelfStack.back();
        std::ostringstream oss;
        bool first = true;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            if (!first) oss << delim;
            if (nextVal.isString()) oss << nextVal.asString();
            else oss << nextVal;
            first = false;
            return true;
        })) {
            return Value(oss.str());
        }
        if (self.isObjType(ObjType::SET)) {
            auto s = static_cast<ObjSet*>(self.asObj());
            if (s->liveSize() == 0) return Value(std::string(""));
            std::ostringstream setOss;
            bool firstElem = true;
            for (size_t i = 0; i < s->storageSize(); ++i) {
                if (!s->isAlive(i)) continue;
                if (!firstElem) setOss << delim;
                setOss << s->keyAt(i);
                firstElem = false;
            }
            return Value(setOss.str());
        } else if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            if (l->vec.empty()) return Value(std::string(""));
            bool allStrings = true; size_t totalLen = 0;
            for (const auto& e : l->vec) {
                if (!e.isString()) { allStrings = false; break; }
                totalLen += e.asString().size();
            }
            if (allStrings) {
                std::string result;
                result.reserve(totalLen + delim.size() * (l->vec.size() - 1));
                result.append(l->vec[0].asString());
                for (size_t i = 1; i < l->vec.size(); ++i) { result.append(delim); result.append(l->vec[i].asString()); }
                return Value(result);
            }
            std::ostringstream listOss;
            for (size_t i = 0; i < l->vec.size(); ++i) { if (i > 0) listOss << delim; listOss << l->vec[i]; }
            return Value(listOss.str());
        }
        return expectContainer("join");
    };
    VM::activeVM->registerJoinOperation(regMethod(VM::activeVM->listProto, "join", {"delim"}, joinFn));
    regMethod(VM::activeVM->stringProto, "join", {"delim"}, joinFn);
    VM::activeVM->registerJoinOperation(regMethod(VM::activeVM->setProto, "join", {"delim"}, joinFn));

    auto applyMathVectorOp = [expectContainer](const Value& val, auto opBody) -> Value {
        if (val.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(val.asObj());
            ObjList* result = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(result);
            if (l->vec.empty()) return Value(result);
            Value acc = l->vec[0]; 
            GcValueGuard accGuard(acc);
            result->vec.push_back(acc);
            for (size_t i = 1; i < l->vec.size(); ++i) { acc = opBody(acc, l->vec[i]); result->vec.push_back(acc); }
            return Value(result);
        } else if (val.isObjType(ObjType::REAL_MATRIX)) {
            auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
            auto v = m.rawData();
            if (v.empty()) return Value(RealMatrix(m.getRows(), m.getCols(), v));
            for (size_t i = 1; i < v.size(); ++i) {
                Value res = opBody(Value(v[i - 1]), Value(v[i]));
                v[i] = res.asFloat();
            }
            return Value(RealMatrix(m.getRows(), m.getCols(), v));
        } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
            auto v = m.rawData();
            if (v.empty()) return Value(ComplexMatrix(m.getRows(), m.getCols(), v));
            for (size_t i = 1; i < v.size(); ++i) {
                Value res = opBody(Value(v[i - 1]), Value(v[i]));
                v[i] = res.asComplex();
            }
            return Value(ComplexMatrix(m.getRows(), m.getCols(), v));
        } else if (val.isObjType(ObjType::SYM_MATRIX)) {
            auto& m = static_cast<ObjSymMatrix*>(val.asObj())->mat;
            auto v = m.rawData();
            if (v.empty()) return Value(SymMatrix(m.getRows(), m.getCols(), v));
            for (size_t i = 1; i < v.size(); ++i) {
                Value res = opBody(Value(v[i - 1]), Value(v[i]));
                v[i] = res.asSymbolic();
            }
            return Value(SymMatrix(m.getRows(), m.getCols(), v));
        }
        JC2_THROW(TypeError, "cumsum/cumprod expects a numeric vector or list.");
        };

    auto cumsumFn = [applyMathVectorOp](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return applyMathVectorOp(self, [](const Value& a, const Value& b) { return a + b; });
    };
    regMethod(VM::activeVM->listProto, "cumsum", {}, cumsumFn);

    auto cumprodFn = [applyMathVectorOp](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return applyMathVectorOp(self, [](const Value& a, const Value& b) { return a * b; });
    };
    regMethod(VM::activeVM->listProto, "cumprod", {}, cumprodFn);

    auto diffsFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(self.asObj());
            if (l->vec.size() < 2) JC2_THROW(RuntimeError, "diffs() requires at least 2 elements.");
            ObjList* result = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(result);
            for (size_t i = 0; i < l->vec.size() - 1; ++i) result->vec.push_back(l->vec[i + 1] - l->vec[i]);
            return Value(result);
        }
        JC2_THROW(TypeError, "diffs() expects a numeric vector or list.");
    };
    regMethod(VM::activeVM->listProto, "diffs", {}, diffsFn);

    auto findFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value target = args[0];
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            const auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
            if (!target.isNumber()) return Value::fromInt32(-1);
            double t = target.asFloat();
            for (int i=0; i<m.getRows(); ++i)
                for (int j=0; j<m.getCols(); ++j)
                    if (m(i,j) == t) return Value(RealMatrix(1,2,{static_cast<double>(i),static_cast<double>(j)}));
            return Value::fromInt32(-1);
        } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            const auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
            if (!target.isNumber() && !target.isComplex()) return Value::fromInt32(-1);
            Complex t = target.asComplex();
            for (int i=0; i<m.getRows(); ++i)
                for (int j=0; j<m.getCols(); ++j)
                    if (m(i,j) == t) return Value(RealMatrix(1,2,{static_cast<double>(i),static_cast<double>(j)}));
            return Value::fromInt32(-1);
        } else if (self.isObjType(ObjType::SYM_MATRIX)) {
            const auto& m = static_cast<ObjSymMatrix*>(self.asObj())->mat;
            if (!target.isSymbolic() && !target.isNumber() && !target.isBigInt() && !target.isObjType(ObjType::FRACTION) && !target.isComplex()) return Value::fromInt32(-1);
            SymExpr t = target.asSymbolic();
            for (int i=0; i<m.getRows(); ++i)
                for (int j=0; j<m.getCols(); ++j)
                    if (m(i,j) == t) return Value(RealMatrix(1,2,{static_cast<double>(i),static_cast<double>(j)}));
            return Value::fromInt32(-1);
        }
        JC2_THROW(TypeError, "find() expects a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "find", {"val"}, findFn);

    // fill, linspace
    reg("fill", { 2 }, [](const std::vector<Value>& args) -> Value { int n = static_cast<int>(std::round(args[1].asFloat())); if (n < 0) JC2_THROW(RuntimeError, "count must be non-negative."); return Value(RealMatrix(1, n, std::vector<double>(n, args[0].asFloat()))); }, {"val", "n"});
    reg("linspace", { 3 }, [](const std::vector<Value>& args) -> Value { double a = args[0].asFloat(), b = args[1].asFloat(); int n = static_cast<int>(std::round(args[2].asFloat())); if (n < 1) JC2_THROW(RuntimeError, "requires n >= 1."); std::vector<double> v(n); if (n == 1) v[0] = a; else { for (int i = 0; i < n; ++i) v[i] = a + (b - a) * i / (n - 1); } return Value(RealMatrix(1, n, v)); }, {"a", "b", "n"});

    auto charPolyFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        std::string var = !args[0].isUninit() ? (args[0].isString() ? args[0].asString() : args[0].toString()) : "_lambda";
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.charPoly(var));
        return Value(self.asSymMatrix().charPoly(var));
    };
    regMethod(VM::activeVM->matrixProto, "charPoly", {"var"}, charPolyFn, 1);

    auto kronFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        const Value& other = args[0];
        const bool selfReal = self.isObjType(ObjType::REAL_MATRIX);
        const bool otherReal = other.isObjType(ObjType::REAL_MATRIX);
        const bool selfComplex = self.isObjType(ObjType::COMPLEX_MATRIX);
        const bool otherComplex = other.isObjType(ObjType::COMPLEX_MATRIX);

        if (selfReal && otherReal) {
            return Value(self.asRealMatrix().kroneckerProduct(other.asRealMatrix()));
        }
        if ((selfReal || selfComplex) && (otherReal || otherComplex)) {
            return Value(self.asComplexMatrix().kroneckerProduct(other.asComplexMatrix()));
        }
        return Value(self.asSymMatrix().kroneckerProduct(other.asSymMatrix()));
    };
    regMethod(VM::activeVM->matrixProto, "kron", {"B"}, kronFn);

    auto jacobianFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        std::vector<std::string> vars;
        if (args[0].isObjType(ObjType::LIST)) {
            for (const auto& v : static_cast<ObjList*>(args[0].asObj())->vec) {
                vars.push_back(v.isString() ? v.asString() : v.toString());
            }
        } else {
            JC2_THROW(TypeError, "jacobian() expects a list of variables.");
        }
        return Value(self.asSymMatrix().jacobian(vars));
    };
    regMethod(VM::activeVM->matrixProto, "jacobian", {"vars"}, jacobianFn);

    auto hessianFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        std::vector<std::string> vars;
        if (args[0].isObjType(ObjType::LIST)) {
            for (const auto& v : static_cast<ObjList*>(args[0].asObj())->vec) {
                vars.push_back(v.isString() ? v.asString() : v.toString());
            }
        } else {
            JC2_THROW(TypeError, "hessian() expects a list of variables.");
        }
        return Value(self.asSymMatrix().hessian(vars));
    };
    regMethod(VM::activeVM->matrixProto, "hessian", {"vars"}, hessianFn);
}

// =================================================================
// [19] Dict / Instance 属性大一统透视 API
// =================================================================

void BuiltinRegistry::registerListConversion() {
    reg("toList", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value arg = args[0];
        if (arg.isObjType(ObjType::LIST)) return arg;
        

        if (arg.isObjType(ObjType::REAL_MATRIX)) {
            const auto& m = static_cast<ObjRealMatrix*>(arg.asObj())->mat;
            ObjList* rows = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(rows);
            for (int i = 0; i < m.getRows(); ++i) {
                ObjList* row = GcHeap::get().allocate<ObjList>();
                for (int j = 0; j < m.getCols(); ++j) row->vec.push_back(Value(m(i, j)));
                rows->vec.push_back(Value(row));
            }
            return Value(rows);
        }
        if (arg.isObjType(ObjType::COMPLEX_MATRIX)) {
            const auto& m = static_cast<ObjComplexMatrix*>(arg.asObj())->mat;
            ObjList* rows = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(rows);
            for (int i = 0; i < m.getRows(); ++i) {
                ObjList* row = GcHeap::get().allocate<ObjList>();
                for (int j = 0; j < m.getCols(); ++j) row->vec.push_back(Value(m(i, j)));
                rows->vec.push_back(Value(row));
            }
            return Value(rows);
        }
        if (arg.isObjType(ObjType::SYM_MATRIX)) {
            const auto& m = static_cast<ObjSymMatrix*>(arg.asObj())->mat;
            ObjList* rows = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(rows);
            for (int i = 0; i < m.getRows(); ++i) {
                ObjList* row = GcHeap::get().allocate<ObjList>();
                for (int j = 0; j < m.getCols(); ++j) row->vec.push_back(Value(m(i, j)));
                rows->vec.push_back(Value(row));
            }
            return Value(rows);
        }
        if (arg.isString()) {
            ObjList* L = GcHeap::get().allocate<ObjList>();
            ObjString* objStr = arg.asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char c : str) L->vec.push_back(Value(std::string(1, c)));
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) L->vec.push_back(Value(utf8::substring(str, i, 1, false)));
            }
            return Value(L);
        }
        if (arg.isObjType(ObjType::SET)) {
            ObjList* L = GcHeap::get().allocate<ObjList>();
            for (const auto& val : static_cast<ObjSet*>(arg.asObj())->entries()) L->vec.push_back(val);
            return Value(L);
        }
        ObjList* L = GcHeap::get().allocate<ObjList>();
        L->vec.push_back(arg);
        return Value(L);
        }, {"v"}, "", {}, "", 0, {}, {}, TypeSig::bt(BuiltinType::LIST));

    reg("toArray", { 1 }, [this](const std::vector<Value>& args) -> Value {
        Value arg = args[0];
        // 字符串不走迭代路径：本函数做数值数组化，字符→数字没有既定语义。
        // （iterateIterable 现在认识字符串，不显式挡住就会改成 asFloat 抛错，错误信息退化。）
        if (arg.isString()) JC2_THROW(TypeError, "expects a List or Iterable.");
        std::vector<double> flat;
        if (helpers::iterateIterable(arg, [&](const Value& nextVal) {
            flat.push_back(nextVal.asFloat());
            return true;
        })) {
            return Value(RealMatrix(1, static_cast<int>(flat.size()), flat));
        }
        if (!arg.isObjType(ObjType::LIST)) JC2_THROW(TypeError, "expects a List or Iterable.");
        const auto& L = static_cast<ObjList*>(arg.asObj())->vec;
        std::vector<double> listFlat;
        for (const auto& v : L) listFlat.push_back(v.asFloat());
        return Value(RealMatrix(1, static_cast<int>(listFlat.size()), listFlat));
        }, {"v"});

    reg("toMatrix", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX) || args[0].isObjType(ObjType::COMPLEX_MATRIX) || args[0].isObjType(ObjType::SYM_MATRIX)) return args[0];
        if (!args[0].isObjType(ObjType::LIST)) JC2_THROW(TypeError, "expects a List or matrix.");
        const auto& L = static_cast<ObjList*>(args[0].asObj())->vec;
        if (L.empty()) return Value(RealMatrix(0, 0));
        Value first = L[0];
        bool isNested = first.isObjType(ObjType::LIST);
        auto isReal = [](const Value& v) { return v.isNumber() || v.isBigInt() || v.isObjType(ObjType::FRACTION); };
        auto isNumeric = [](const Value& v) { return v.isNumber() || v.isBigInt() || v.isObjType(ObjType::FRACTION) || v.isComplex(); };
        auto isStr = [](const Value& v) { return v.isString(); };
        auto isSym = [](const Value& v) { return v.isSymbolic(); };
        auto valToStr = [](const Value& v) -> std::string { if (v.isString()) return v.asString(); std::ostringstream oss; oss << v; return oss.str(); };

        if (!isNested) {
            JC2_THROW(TypeError, "toMatrix() expects a List of Lists.");
        }

        int rows = static_cast<int>(L.size()), cols = -1; bool allReal = true, allNum = true, allSym = true;
        std::vector<std::vector<Value>> grid;
        for (const auto& rowVal : L) {
            if (!rowVal.isObjType(ObjType::LIST)) JC2_THROW(TypeError, "expects uniform List of Lists.");
            const auto& rowList = static_cast<ObjList*>(rowVal.asObj())->vec;
            if (cols == -1) cols = static_cast<int>(rowList.size()); else if (static_cast<int>(rowList.size()) != cols) JC2_THROW(TypeError, "rows must have equal length.");
            std::vector<Value> rowVec;
            for (const auto& v : rowList) { if (!isReal(v)) allReal = false; if (!isNumeric(v)) allNum = false; if (!isSym(v) && !isNumeric(v)) allSym = false; rowVec.push_back(v); }
            grid.push_back(std::move(rowVec));
        }
        if (cols <= 0) return Value(RealMatrix(0, 0));
        // grid 按行给出；构造收存储序（列优先），故外层走列、内层走行
        if (allReal) { std::vector<double> flatReal; for (int j = 0; j < cols; ++j) for (int i = 0; i < rows; ++i) flatReal.push_back(grid[i][j].asFloat()); return Value(RealMatrix(rows, cols, flatReal)); }
        if (allNum) { std::vector<Complex> flatComp; for (int j = 0; j < cols; ++j) for (int i = 0; i < rows; ++i) flatComp.push_back(grid[i][j].asComplex()); return Value(ComplexMatrix(rows, cols, flatComp)); }
        if (allSym) { std::vector<SymExpr> flatSym; for (int j = 0; j < cols; ++j) for (int i = 0; i < rows; ++i) flatSym.push_back(grid[i][j].asSymbolic()); return Value(SymMatrix(rows, cols, flatSym)); }
        JC2_THROW(TypeError, "toMatrix() cannot convert mixed types to a matrix.");
        }, {"v"}, "", {}, "", 0, {}, {}, TypeSig::of({ BuiltinType::REALMAT, BuiltinType::COMPLEXMAT, BuiltinType::SYMMAT }));

    reg("zip", { 2 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::LIST) || args[1].isObjType(ObjType::LIST)) {
            auto extractL = [](const Value& v) -> std::vector<Value> {
                if (v.isObjType(ObjType::LIST)) return static_cast<ObjList*>(v.asObj())->vec;
                std::vector<Value> L;
                if (v.isObjType(ObjType::REAL_MATRIX)) { for (double d : static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()) L.push_back(Value(d)); }
                else if (v.isObjType(ObjType::COMPLEX_MATRIX)) { for (const auto& c : static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData()) L.push_back(Value(c)); }
                else if (v.isObjType(ObjType::SYM_MATRIX)) { for (const auto& s : static_cast<ObjSymMatrix*>(v.asObj())->mat.rawData()) L.push_back(Value(s)); }
                else L.push_back(v);
                return L;
                };
            auto a = extractL(args[0]), b = extractL(args[1]);
            if (a.size() != b.size()) JC2_THROW(MathError, "zip() requires same length.");
            ObjList* result = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(result);
            for (size_t i = 0; i < a.size(); ++i) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(a[i]); pair->vec.push_back(b[i]); pair->is_frozen = true;
                result->vec.push_back(Value(pair));
            }
            return Value(result);
        }

        bool hasSym = args[0].isObjType(ObjType::SYM_MATRIX) || args[1].isObjType(ObjType::SYM_MATRIX);
        bool hasComplex = args[0].isObjType(ObjType::COMPLEX_MATRIX) || args[1].isObjType(ObjType::COMPLEX_MATRIX);

        auto getLenAndFetch = [](const Value& v, int i, bool toString, bool toComplex, bool toSym) -> Value {
            if (v.isObjType(ObjType::SYM_MATRIX)) {
                if (toString) { std::ostringstream oss; oss << Value(static_cast<ObjSymMatrix*>(v.asObj())->mat.rawData()[i]); return Value(oss.str()); }
                return Value(static_cast<ObjSymMatrix*>(v.asObj())->mat.rawData()[i]);
            }
            if (v.isObjType(ObjType::COMPLEX_MATRIX)) {
                if (toString) { std::ostringstream oss; oss << Value(static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData()[i]); return Value(oss.str()); }
                if (toSym) return Value(SymExpr(static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData()[i]));
                return Value(static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData()[i]);
            }
            if (v.isObjType(ObjType::REAL_MATRIX)) {
                if (toString) { std::ostringstream oss; oss << Value(static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()[i]); return Value(oss.str()); }
                if (toSym) return Value(SymExpr(static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()[i]));
                if (toComplex) return Value(Complex(static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()[i]));
                return Value(static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()[i]);
            }
            return v;
            };

        auto getLen = [](const Value& v) {
            if (v.isObjType(ObjType::SYM_MATRIX)) return static_cast<ObjSymMatrix*>(v.asObj())->mat.rawData().size();
            if (v.isObjType(ObjType::COMPLEX_MATRIX)) return static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData().size();
            if (v.isObjType(ObjType::REAL_MATRIX)) return static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData().size();
            return size_t(1);
            };

        int nA = static_cast<int>(getLen(args[0])), nB = static_cast<int>(getLen(args[1]));
        if (nA != nB) JC2_THROW(MathError, "zip() vectors must have same length.");
        int n = nA;

        if (hasSym) {
            std::vector<SymExpr> flatSym(n * 2);
            for (int i = 0; i < n; ++i) { flatSym[i * 2] = getLenAndFetch(args[0], i, false, false, true).asSymbolic(); flatSym[i * 2 + 1] = getLenAndFetch(args[1], i, false, false, true).asSymbolic(); }
            return Value(SymMatrix(n, 2, flatSym));
        }
        if (hasComplex) {
            std::vector<Complex> flatComp(n * 2);
            for (int i = 0; i < n; ++i) { flatComp[i * 2] = getLenAndFetch(args[0], i, false, true, false).asComplex(); flatComp[i * 2 + 1] = getLenAndFetch(args[1], i, false, true, false).asComplex(); }
            return Value(ComplexMatrix(n, 2, flatComp));
        }
        std::vector<double> flatReal(n * 2);
        for (int i = 0; i < n; ++i) { flatReal[i * 2] = getLenAndFetch(args[0], i, false, false, false).asFloat(); flatReal[i * 2 + 1] = getLenAndFetch(args[1], i, false, false, false).asFloat(); }
        return Value(RealMatrix(n, 2, flatReal));
        }, {"a", "b"});

    auto regMethod = [](ObjClass* proto, const std::string& name, std::vector<std::string> paramNames, NativeCallable fn, int defaultCount = 0) -> ObjClosure* {
        if (!proto) return nullptr;
        auto closure = GcHeap::get().allocate<ObjClosure>(paramNames, std::vector<bool>(paramNames.size(), false), name, nullptr);
        closure->nativeFn = std::make_any<NativeCallable>(fn);
        closure->padOptionals = true;   // 原型方法：可选形参按 uninit 补位（见 ObjClosure::padOptionalArgs）
        for (int i = 0; i < defaultCount; ++i) {
            closure->defaultValues.push_back(Value::uninit());
        }
        proto->properties[name] = {Value(closure), false, false};
        return closure;
    };

    auto enumerateFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int start = !args[0].isUninit() ? static_cast<int>(std::round(args[0].asFloat())) : 0;
        ObjList* result = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(result);
        
        int idx = start;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            ObjList* pair = GcHeap::get().allocate<ObjList>();
            pair->vec.push_back(Value::fromInt32(idx++));
            pair->vec.push_back(nextVal);
            pair->is_frozen = true;
            result->vec.push_back(Value(pair));
            return true;
        })) {
            return Value(result);
        }
        
        if (self.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(self.asObj())->entries()) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(Value::fromInt32(idx++));
                pair->vec.push_back(e);
                pair->is_frozen = true;
                result->vec.push_back(Value(pair));
            }
        } else if (self.isObjType(ObjType::LIST)) {
            for (const auto& e : static_cast<ObjList*>(self.asObj())->vec) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(Value::fromInt32(idx++));
                pair->vec.push_back(e);
                pair->is_frozen = true;
                result->vec.push_back(Value(pair));
            }
        } else if (self.isObjType(ObjType::REAL_MATRIX)) {
            for (double d : static_cast<ObjRealMatrix*>(self.asObj())->mat.rawData()) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(Value::fromInt32(idx++));
                pair->vec.push_back(Value(d));
                pair->is_frozen = true;
                result->vec.push_back(Value(pair));
            }
        } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            for (const auto& c : static_cast<ObjComplexMatrix*>(self.asObj())->mat.rawData()) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(Value::fromInt32(idx++));
                pair->vec.push_back(Value(c));
                pair->is_frozen = true;
                result->vec.push_back(Value(pair));
            }
        } else if (self.isString()) {
            ObjString* objStr = self.asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char c : str) {
                    ObjList* pair = GcHeap::get().allocate<ObjList>();
                    pair->vec.push_back(Value::fromInt32(idx++));
                    pair->vec.push_back(Value(std::string(1, c)));
                    pair->is_frozen = true;
                    result->vec.push_back(Value(pair));
                }
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) {
                    ObjList* pair = GcHeap::get().allocate<ObjList>();
                    pair->vec.push_back(Value::fromInt32(idx++));
                    pair->vec.push_back(Value(utf8::substring(str, i, 1, false)));
                    pair->is_frozen = true;
                    result->vec.push_back(Value(pair));
                }
            }
        } else {
            JC2_THROW(TypeError, "enumerate() expects an iterable.");
        }
        return Value(result);
    };
    regMethod(VM::activeVM->listProto, "enumerate", {"start"}, enumerateFn, 1);
    regMethod(VM::activeVM->matrixProto, "enumerate", {"start"}, enumerateFn, 1);
    regMethod(VM::activeVM->stringProto, "enumerate", {"start"}, enumerateFn, 1);
    regMethod(VM::activeVM->setProto, "enumerate", {"start"}, enumerateFn, 1);

    auto groupByCore = [this](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "groupBy() requires a single-parameter function.");
        
        ObjDict* result = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(result);
        
        auto processElement = [&](const Value& val) {
            jc::checkInterrupt();
            Value key = safeCallValue(f, { val });
            auto it = result->keyMap.find(key);
            if (it != result->keyMap.end()) {
                static_cast<ObjList*>(result->values[it->second].asObj())->vec.push_back(val);
            } else {
                ObjList* groupList = GcHeap::get().allocate<ObjList>();
                groupList->vec.push_back(val);
                result->set(key, Value(groupList));
            }
        };

        if (helpers::iterateIterable(argList, [&](const Value& nextVal) {
            processElement(nextVal);
            return true;
        })) {
            return Value(result);
        }
        
        if (argList.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(argList.asObj())->entries()) processElement(e);
        } else if (argList.isObjType(ObjType::LIST)) {
            for (const auto& e : static_cast<ObjList*>(argList.asObj())->vec) processElement(e);
        } else if (argList.isObjType(ObjType::REAL_MATRIX)) {
            for (double d : static_cast<ObjRealMatrix*>(argList.asObj())->mat.rawData()) processElement(Value(d));
        } else if (argList.isObjType(ObjType::COMPLEX_MATRIX)) {
            for (const auto& c : static_cast<ObjComplexMatrix*>(argList.asObj())->mat.rawData()) processElement(Value(c));
        } else {
            JC2_THROW(TypeError, "groupBy() expects an iterable.");
        }
        return Value(result);
    };

    auto groupByFn = [groupByCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return groupByCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "groupBy", {"f"}, groupByFn), 8);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "groupBy", {"f"}, groupByFn), 8);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "groupBy", {"f"}, groupByFn), 8);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "groupBy", {"f"}, groupByFn), 8);

    reg("cat", {}, [](const std::vector<Value>& args) -> Value {
        // ★ 统一调用约定：args = [rest_list]
        const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
        if (items.empty()) JC2_THROW(RuntimeError, "cat() expects at least 1 argument.");
        bool hasList = false, hasComplexMat = false, hasSymMat = false;
        for (const auto& a : items) {
            if (a.isObjType(ObjType::LIST)) hasList = true;
            else if (a.isObjType(ObjType::SYM_MATRIX) || a.isSymbolic()) hasSymMat = true;
            else if (a.isObjType(ObjType::COMPLEX_MATRIX) || a.isComplex()) hasComplexMat = true;
            else if (!a.isObjType(ObjType::REAL_MATRIX) && !a.isNumber() && !a.isBigInt() && !a.isObjType(ObjType::FRACTION)) {
                hasList = true;
            }
        }
        if (hasList) {
            ObjList* result = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(result);
            for (const auto& a : items) {
                if (a.isObjType(ObjType::LIST)) { for (const auto& e : static_cast<ObjList*>(a.asObj())->vec) result->vec.push_back(e); }
                else result->vec.push_back(a);
            }
            return Value(result);
        }
        if (hasSymMat) {
            std::vector<SymExpr> flatSym;
            for (const auto& a : items) {
                if (a.isObjType(ObjType::SYM_MATRIX)) { auto d = static_cast<ObjSymMatrix*>(a.asObj())->mat.rawData(); flatSym.insert(flatSym.end(), d.begin(), d.end()); }
                else if (a.isObjType(ObjType::COMPLEX_MATRIX)) { for (auto d : static_cast<ObjComplexMatrix*>(a.asObj())->mat.rawData()) flatSym.push_back(SymExpr(d)); }
                else if (a.isObjType(ObjType::REAL_MATRIX)) { for (auto d : static_cast<ObjRealMatrix*>(a.asObj())->mat.rawData()) flatSym.push_back(SymExpr(d)); }
                else { flatSym.push_back(a.asSymbolic()); }
            }
            return Value(SymMatrix(1, static_cast<int>(flatSym.size()), flatSym));
        }
        if (hasComplexMat) {
            std::vector<Complex> flatComp;
            for (const auto& a : items) {
                if (a.isObjType(ObjType::COMPLEX_MATRIX)) { auto d = static_cast<ObjComplexMatrix*>(a.asObj())->mat.rawData(); flatComp.insert(flatComp.end(), d.begin(), d.end()); }
                else if (a.isObjType(ObjType::REAL_MATRIX)) { for (auto d : static_cast<ObjRealMatrix*>(a.asObj())->mat.rawData()) flatComp.push_back(Complex(d)); }
                else { flatComp.push_back(a.asComplex()); }
            }
            return Value(ComplexMatrix(1, static_cast<int>(flatComp.size()), flatComp));
        }
        std::vector<double> flatReal;
        for (const auto& a : items) {
            if (a.isObjType(ObjType::REAL_MATRIX)) { auto d = static_cast<ObjRealMatrix*>(a.asObj())->mat.rawData(); flatReal.insert(flatReal.end(), d.begin(), d.end()); }
            else { flatReal.push_back(a.asFloat()); }
        }
        return Value(RealMatrix(1, static_cast<int>(flatReal.size()), flatReal));
        }, {}, "args");
}

// =================================================================
// [24] Class 内省
// =================================================================

}  // namespace jc

