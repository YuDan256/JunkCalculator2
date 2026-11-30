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

void BuiltinRegistry::registerDictFunctions() {
    auto keysFn = [](const std::vector<Value>&) -> Value {
        return fieldsOfValue(helpers::nativeSelfStack.back(), "keys");
    };
    regMethod(VM::activeVM->dictProto, "keys", {}, keysFn);

    auto valuesFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            for (const auto& [k, v] : ns->fields) L->vec.push_back(*(v.upval->location));
            return Value(L);
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            inst->ownForEach([&](const std::string&, const PropertyDescriptor& v) {
            if (!v.is_local) L->vec.push_back(v.val);
        });
            return Value(L);
        }
        ObjDict* d = helpers::getDictMap(self, "values");
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& v = d->values[_i]; L->vec.push_back(v); }
        return Value(L);
    };
    regMethod(VM::activeVM->dictProto, "values", {}, valuesFn);

    auto hasKeyFn = [](const std::vector<Value>& args) -> Value {
        return hasFieldOfValue(helpers::nativeSelfStack.back(), args[0], "has");
    };
    VM::activeVM->registerDictMemberOperation(regMethod(VM::activeVM->dictProto, "has", {"key"}, hasKeyFn), 0);

    auto dictAddFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            if (!args[0].isString()) JC2_THROW(TypeError, "Namespace keys must be strings.");
            ns->setField(args[0].asString(), args[1]);
            return self;
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            if (!args[0].isString()) JC2_THROW(TypeError, "Instance keys must be strings.");
            inst->setProperty(args[0].asString(), args[1]);
            return self;
        }
        ObjDict* d = helpers::getDictMap(self, "add");
        d->set(args[0], args[1]);
        return self;
    };
    VM::activeVM->registerDictMemberOperation(regMethod(VM::activeVM->dictProto, "add", {"key", "value"}, dictAddFn), 2);

    auto dictClearFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::NAMESPACE)) {
            static_cast<ObjNamespace*>(self.asObj())->clearFields();
            return self;
        }
        if (self.isInstance()) {
            self.asInstance()->clearProperties();
            return self;
        }
        static_cast<ObjDict*>(helpers::getDictMap(self, "clear"))->clear();
        return self;
    };
    regMethod(VM::activeVM->dictProto, "clear", {}, dictClearFn);

    // ★ get(key[, default])：取不到时回退到默认值（默认 none），不抛错。
    auto dictGetFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        // 可选参数省略时注册表用 uninit 占位，这里一律当作"未提供"，回退到 none。
        Value fallback = (args.size() > 1 && !args[1].isUninit()) ? args[1] : Value::none();
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            if (!args[0].isString()) return fallback;
            auto it = ns->fields.find(args[0].asString());
            if (it == ns->fields.end()) return fallback;
            return *(it->second.upval->location);
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            if (!args[0].isString()) return fallback;
            const std::string& k = args[0].asString();
            if (!inst->ownHas(k) || inst->propFlags(k).is_local) return fallback;
            return *inst->ownGet(k);
        }
        ObjDict* d = helpers::getDictMap(self, "get");
        auto it = d->keyMap.find(args[0]);
        if (it == d->keyMap.end()) return fallback;
        return d->values[it->second];
    };
    VM::activeVM->registerDictMemberOperation(regMethod(VM::activeVM->dictProto, "get", {"key", "default"}, dictGetFn, 1), 1);

    // ★ pop(key)：删除并返回对应的值；键不存在时报错（与 removeKey 一致）。
    auto dictPopFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            if (!args[0].isString()) JC2_THROW(TypeError, "Namespace keys must be strings.");
            auto it = ns->fields.find(args[0].asString());
            if (it == ns->fields.end()) JC2_THROW(RuntimeError, "Key not found: " + args[0].toRepr());
            Value out = *(it->second.upval->location);
            GcValueGuard guard(out);
            ns->removeField(args[0].asString());
            return out;
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            if (!args[0].isString()) JC2_THROW(TypeError, "Instance keys must be strings.");
            const std::string& k = args[0].asString();
            if (!inst->ownHas(k)) JC2_THROW(RuntimeError, "Key not found: " + args[0].toRepr());
            Value out = *inst->ownGet(k);
            GcValueGuard guard(out);
            inst->removeProperty(k);
            return out;
        }
        ObjDict* d = helpers::getDictMap(self, "pop");
        auto it = d->keyMap.find(args[0]);
        if (it == d->keyMap.end()) JC2_THROW(RuntimeError, "Key not found: " + args[0].toRepr());
        Value out = d->values[it->second];
        GcValueGuard guard(out);
        d->remove(args[0]);
        return out;
    };
    VM::activeVM->registerDictMemberOperation(regMethod(VM::activeVM->dictProto, "pop", {"key"}, dictPopFn), 3);

    auto removeKeyFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            if (!args[0].isString()) JC2_THROW(TypeError, "Namespace keys must be strings.");
            ns->removeField(args[0].asString());
            return self;
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            if (!args[0].isString()) JC2_THROW(TypeError, "Instance keys must be strings.");
            inst->removeProperty(args[0].asString());
            return self;
        }
        ObjDict* d = helpers::getDictMap(self, "remove");
        d->remove(args[0]);
        return self;
    };
    VM::activeVM->registerDictMemberOperation(regMethod(VM::activeVM->dictProto, "remove", {"key"}, removeKeyFn), 4);

    auto dictMergeFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto getPairs = [](const Value& v) -> std::vector<std::pair<Value, Value>> {
            if (v.isObjType(ObjType::NAMESPACE)) {
                std::vector<std::pair<Value, Value>> res;
                for (const auto& [k, field] : static_cast<ObjNamespace*>(v.asObj())->fields) {
                    res.push_back({Value(k), *(field.upval->location)});
                }
                return res;
            }
            if (v.isInstance()) {
                std::vector<std::pair<Value, Value>> res;
                v.asInstance()->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
                if (!prop.is_local) res.push_back({Value(k), prop.val});
            });
                return res;
            }
            ObjDict* d = helpers::getDictMap(v, "dictMerge");
            std::vector<std::pair<Value, Value>> out;
            out.reserve(d->liveSize());
            for (size_t i = 0; i < d->storageSize(); ++i) {
                if (!d->isAlive(i)) continue;
                out.push_back({d->keyAt(i), d->values[i]});
            }
            return out;
        };
        
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            auto pairs2 = getPairs(args[0]);
            for (const auto& [k, v] : pairs2) {
                if (!k.isString()) JC2_THROW(TypeError, "Namespace keys must be strings.");
                ns->setField(k.asString(), v);
            }
            return self;
        }
        
        if (self.isInstance()) {
            auto inst = self.asInstance();
            auto pairs2 = getPairs(args[0]);
            for (const auto& [k, v] : pairs2) {
                if (!k.isString()) JC2_THROW(TypeError, "Instance keys must be strings.");
                inst->setProperty(k.asString(), v);
            }
            return self;
        }

        ObjDict* d1 = helpers::getDictMap(self, "dictMerge");
        auto pairs2 = getPairs(args[0]);
        for (const auto& [k, v] : pairs2) {
            d1->set(k, v);
        }
        return self;
    };
    regMethod(VM::activeVM->dictProto, "merge", {"d2"}, dictMergeFn);

    auto dictPairsFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            for (const auto& [k, v] : ns->fields) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(Value(k));
                pair->vec.push_back(*(v.upval->location));
                pair->is_frozen = true;
                L->vec.push_back(Value(pair));
            }
            return Value(L);
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            inst->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
            if (prop.is_local) return;
            ObjList* pair = GcHeap::get().allocate<ObjList>();
            pair->vec.push_back(Value(k));
            pair->vec.push_back(prop.val);
            pair->is_frozen = true;
            L->vec.push_back(Value(pair));
        });
            return Value(L);
        }
        ObjDict* d = helpers::getDictMap(self, "dictPairs");
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            ObjList* pair = GcHeap::get().allocate<ObjList>();
            pair->vec.push_back(k);
            pair->vec.push_back(v);
            pair->is_frozen = true;
            L->vec.push_back(Value(pair));
        }
        return Value(L);
    };
    regMethod(VM::activeVM->dictProto, "entries", {}, dictPairsFn);
}

// =================================================================
// [20] List & Conversion
// =================================================================

}  // namespace jc

