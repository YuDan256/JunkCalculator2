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

void BuiltinRegistry::registerSetFunctions() {

    // ═══ 构造 ═══
    reg("toSet", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::SET)) return args[0];
        ObjSet* s = GcHeap::get().allocate<ObjSet>();
        GcObjGuard guard(s);
        if (args[0].isObjType(ObjType::LIST)) {
            for (const auto& v : static_cast<ObjList*>(args[0].asObj())->vec) {
                s->keys.insert(v);
            }
        }
        else if (args[0].isObjType(ObjType::REAL_MATRIX)) {
            for (double d : static_cast<ObjRealMatrix*>(args[0].asObj())->mat.rawData()) {
                Value v(d);
                s->keys.insert(v);
            }
        }
        else if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) {
            for (const auto& c : static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.rawData()) {
                Value v(c);
                s->keys.insert(v);
            }
        }
        else if (args[0].isString()) {
            ObjString* objStr = args[0].asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char c : str) {
                    Value v(std::string(1, c));
                    s->keys.insert(v);
                }
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) {
                    Value v(utf8::substring(str, i, 1, false));
                    s->keys.insert(v);
                }
            }
        }
        else {
            JC2_THROW(TypeError, "toSet() expects a list, array, string, set, or iterable.");
        }
        return Value(s);
        }, {"v"});

    // ═══ 元素操作（引用语义，原地修改）═══
    auto setAddFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET))
            JC2_THROW(TypeError, "add() expects a Set.");
        auto s = static_cast<ObjSet*>(self.asObj());
        s->add(args[0]);
        return self;
    };
    VM::activeVM->registerSetMethodOperation(regMethod(VM::activeVM->setProto, "add", {"val"}, setAddFn), LookupMode::Insert);

    auto setHasFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET)) JC2_THROW(TypeError, "has() expects a Set.");
        auto s = static_cast<ObjSet*>(self.asObj());
        return Value(s->keys.find(args[0]) != s->keys.end());
    };
    VM::activeVM->registerSetMethodOperation(regMethod(VM::activeVM->setProto, "has", {"val"}, setHasFn), LookupMode::Find);

    auto setRemoveFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET))
            JC2_THROW(TypeError, "remove() expects a Set.");
        auto s = static_cast<ObjSet*>(self.asObj());
        s->remove(args[0]);
        return self;
    };
    VM::activeVM->registerSetMethodOperation(regMethod(VM::activeVM->setProto, "remove", {"val"}, setRemoveFn), LookupMode::Erase);

    auto setDiscardFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET))
            JC2_THROW(TypeError, "discard() expects a Set.");
        auto s = static_cast<ObjSet*>(self.asObj());
        s->discard(args[0]);
        return self;
    };
    VM::activeVM->registerSetMethodOperation(regMethod(VM::activeVM->setProto, "discard", {"val"}, setDiscardFn), LookupMode::Discard);

    auto setClearFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET))
            JC2_THROW(TypeError, "clear() expects a Set.");
        auto s = static_cast<ObjSet*>(self.asObj());
        s->clear();
        return self;
    };
    regMethod(VM::activeVM->setProto, "clear", {}, setClearFn);

    auto setPopFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET))
            JC2_THROW(TypeError, "pop() expects a Set.");
        auto s = static_cast<ObjSet*>(self.asObj());
        return s->pop();
    };
    regMethod(VM::activeVM->setProto, "pop", {}, setPopFn);

    // ═══ 集合运算（返回新 Set）═══
    auto setUnionFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "union() expects two Sets.");
        return self | args[0];
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "union", {"b"}, setUnionFn), 0);

    auto setIntersectFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "intersection() expects two Sets.");
        return self & args[0];
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "intersection", {"b"}, setIntersectFn), 1);

    auto setDiffFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "difference() expects two Sets.");
        auto a = static_cast<ObjSet*>(self.asObj());
        auto b = static_cast<ObjSet*>(args[0].asObj());
        ObjSet* result = GcHeap::get().allocate<ObjSet>();
        GcObjGuard guard(result);
        for (size_t _i = 0; _i < a->storageSize(); ++_i) { if (!a->isAlive(_i)) continue; const Value& val = a->keyAt(_i);
            if (b->keys.find(val) == b->keys.end()) {
                result->keys.insert(val);
            }
        }
        return Value(result);
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "difference", {"b"}, setDiffFn), 2);

    auto setSymDiffFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "symDiff() expects two Sets.");
        return bitXor(self, args[0]);
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "symDiff", {"b"}, setSymDiffFn), 3);

    // ═══ 集合关系谓词 ═══
    auto isSubsetFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "issubset() expects two Sets.");
        auto a = static_cast<ObjSet*>(self.asObj());
        auto b = static_cast<ObjSet*>(args[0].asObj());
        for (size_t _i = 0; _i < a->storageSize(); ++_i) { if (!a->isAlive(_i)) continue; const Value& val = a->keyAt(_i);
            if (b->keys.find(val) == b->keys.end()) return Value(false);
        }
        return Value(true);
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "issubset", {"b"}, isSubsetFn), 4);

    auto isSupersetFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "issuperset() expects two Sets.");
        auto a = static_cast<ObjSet*>(self.asObj());
        auto b = static_cast<ObjSet*>(args[0].asObj());
        for (size_t _i = 0; _i < b->storageSize(); ++_i) { if (!b->isAlive(_i)) continue; const Value& val = b->keyAt(_i);
            if (a->keys.find(val) == a->keys.end()) return Value(false);
        }
        return Value(true);
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "issuperset", {"b"}, isSupersetFn), 5);

    auto isDisjointFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "isdisjoint() expects two Sets.");
        auto a = static_cast<ObjSet*>(self.asObj());
        auto b = static_cast<ObjSet*>(args[0].asObj());
        for (size_t _i = 0; _i < a->storageSize(); ++_i) { if (!a->isAlive(_i)) continue; const Value& val = a->keyAt(_i);
            if (b->keys.find(val) != b->keys.end()) return Value(false);
        }
        return Value(true);
    };
    VM::activeVM->registerSetAlgebraOperation(regMethod(VM::activeVM->setProto, "isdisjoint", {"b"}, isDisjointFn), 6);

    // ═══ 笛卡尔积 ═══
    auto setProductFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET) || !args[0].isObjType(ObjType::SET))
            JC2_THROW(TypeError, "cartesian() expects two Sets.");
        // 直接触发刚写好的重载 *
        return self * args[0];
    };
    regMethod(VM::activeVM->setProto, "cartesian", {"b"}, setProductFn);

    // ═══ 集合幂集 ═══
    auto setPowFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::SET))
            JC2_THROW(TypeError, "powerSet() expects a Set.");

        auto s = static_cast<ObjSet*>(self.asObj());
        std::vector<Value> values;
        values.reserve(s->liveSize());
        for (size_t i = 0; i < s->storageSize(); ++i) {
            if (s->isAlive(i)) values.push_back(s->keyAt(i));
        }
        int n = static_cast<int>(values.size());
        if (n > 20)
            JC2_THROW(MathError, "Set size too large for powerset (max 20 elements).");

        ObjSet* result = GcHeap::get().allocate<ObjSet>();
        GcObjGuard guard(result);
        int limit = 1 << n;  // 2^n
        const auto& raw = values;

        for (int mask = 0; mask < limit; ++mask) {
            jc::checkInterrupt();
            ObjSet* sub = GcHeap::get().allocate<ObjSet>();
            for (int i = 0; i < n; ++i) {
                if (mask & (1 << i)) {
                    sub->keys.insert(raw[i]);
                }
            }
            sub->is_frozen = true;
            sub->is_hashable_cached = true;
            Value subVal(sub);
            result->keys.insert(subVal);
        }
        return Value(result);
    };
    regMethod(VM::activeVM->setProto, "powerSet", {}, setPowFn);
}

// =================================================================
// [CAS] 符号计算与计算机代数系统
// =================================================================

}  // namespace jc

