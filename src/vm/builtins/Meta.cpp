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

void BuiltinRegistry::registerIntrospection() {
    reg("isinstance", { 1, 2 }, [](const std::vector<Value>& args) -> Value {
        if (args.size() == 1) {
            // 单参数：检测是否为任意类的实例
            return Value(args[0].isInstance());
        }
        // 双参数：检测是否为指定类（含继承链与 trait 组合）的实例
        if (!args[0].isInstance()) return Value(false);
        if (!args[1].isClass())
            JC2_THROW(TypeError, "isinstance() second argument must be a class.");
        auto inst = args[0].asInstance();
        auto cls = static_cast<ObjClass*>(args[1].asObj());
        return Value(inst->classDef->conformsTo(cls));
        }, {"obj", "cls"});    
    reg("isiterable", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value v = args[0];
        if (v.isObjType(ObjType::LIST) || v.isObjType(ObjType::DICT) || v.isObjType(ObjType::SET) ||
            v.isString() || v.isObjType(ObjType::REAL_MATRIX) || v.isObjType(ObjType::COMPLEX_MATRIX) ||
            v.isObjType(ObjType::SYM_MATRIX)) return Value(true);
        if (v.isInstance()) {
            if (helpers::hasDunder(v, "__iter__") || helpers::hasDunder(v, "__next__")) return Value(true);
        }
        return Value(false);
    }, {"obj"});
    reg("iscallable", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value v = args[0];
        if (v.isFunctionClosure() || v.isClass() || v.isString()) return Value(true);
        if (v.isType()) { if (static_cast<ObjTypeDef*>(v.asObj())->converter) return Value(true); }
        if (v.isInstance()) { if (helpers::hasDunder(v, "__call__")) return Value(true); }
        return Value(false);
    }, {"obj"});
    // trait 与 class 共用同一个类型（type(T) is class_type 对两者都为 true），
    // 运行期差别只在"不可实例化"，所以区分手段是谓词而不是另立类型。
    // trait 定义 → true；class、实例、其他一切 → false（与本族其余谓词一致，不报错）。
    reg("istrait", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value v = args[0];
        if (v.isClass()) return Value(static_cast<ObjClass*>(v.asObj())->isTrait);
        return Value(false);
    }, {"obj"});
    reg("isindexable", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value v = args[0];
        if (v.isObjType(ObjType::LIST) || v.isObjType(ObjType::DICT) || v.isString() ||
            v.isObjType(ObjType::REAL_MATRIX) || v.isObjType(ObjType::COMPLEX_MATRIX) ||
            v.isObjType(ObjType::SYM_MATRIX)) return Value(true);
        if (v.isInstance()) { if (helpers::hasDunder(v, "__getitem__")) return Value(true); }
        return Value(false);
    }, {"obj"});
    reg("ishashable", { 1 }, [](const std::vector<Value>& args) -> Value {
        try { return Value(args[0].isHashable()); } catch (...) { return Value(false); }
    }, {"obj"});
    // Reflection lives on the receiver prototypes, not in the global namespace.
    auto fieldsFn = [](const std::vector<Value>&) -> Value {
        return fieldsOfValue(helpers::nativeSelfStack.back(), "fields");
    };
    auto fieldInfoFn = [](const std::vector<Value>& args) -> Value {
        return fieldInfoOfValue(helpers::nativeSelfStack.back(), args[0], "fieldInfo");
    };
    auto nameFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isClass()) return Value(static_cast<ObjClass*>(self.asObj())->name);
        if (self.isInstance()) {
            auto inst = self.asInstance();
            return inst->classDef ? Value(inst->classDef->name) : Value::none();
        }
        if (self.isObjType(ObjType::NAMESPACE))
            return Value(static_cast<ObjNamespace*>(self.asObj())->name);
        return Value::none();
    };
    auto classDefFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isInstance()) JC2_THROW(TypeError, "classDef() expects an instance.");
        return Value(self.asInstance()->classDef);
    };
    auto superclassFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isInstance()) JC2_THROW(TypeError, "superclass() expects an instance.");
        ObjClass* cls = self.asInstance()->classDef;
        return cls && cls->parent ? Value(cls->parent) : Value::none();
    };
    auto parentFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isClass()) JC2_THROW(TypeError, "parent() expects a class.");
        ObjClass* cls = static_cast<ObjClass*>(self.asObj());
        return cls->parent ? Value(cls->parent) : Value::none();
    };
    auto staticsFn = [](const std::vector<Value>&) -> Value {
        return staticsOfValue(helpers::nativeSelfStack.back(), "statics");
    };
    auto containerLenFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isInstance()) {
            return Value::fromInt32(static_cast<int32_t>(self.asInstance()->ownSize()));
        }
        if (self.isObjType(ObjType::NAMESPACE))
            return Value::fromInt32(static_cast<int32_t>(static_cast<ObjNamespace*>(self.asObj())->fields.size()));
        if (self.isClass()) {
            Value names = staticsOfValue(self, "len");
            return Value::fromInt32(static_cast<int32_t>(static_cast<ObjList*>(names.asObj())->vec.size()));
        }
        JC2_THROW(TypeError, "len() expects an Instance, Namespace, or Class.");
    };
    auto addMemberFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!args[0].isString()) JC2_THROW(TypeError, "add() key must be a string.");
        const std::string& key = args[0].asString();
        if (self.isInstance()) {
            self.asInstance()->setProperty(key, args[1]);
            return self;
        }
        if (self.isObjType(ObjType::NAMESPACE)) {
            static_cast<ObjNamespace*>(self.asObj())->setField(key, args[1]);
            return self;
        }
        if (self.isClass()) {
            auto cls = static_cast<ObjClass*>(self.asObj());
            if (cls->is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen Class.");
            auto it = cls->properties.find(key);
            if (it != cls->properties.end()) {
                if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot modify const property '" + key + "'.");
                if (!it->second.is_static || it->second.is_field_decl)
                    JC2_THROW(RuntimeError, "Cannot redefine instance member '" + key + "' as static.");
                it->second.val = args[1];
            } else {
                cls->properties[key] = { args[1], false, false, false, true };
            }
            return self;
        }
        JC2_THROW(TypeError, "add() expects an Instance, Namespace, or Class.");
    };
    auto removeMemberImpl = [](bool silent, const char* what) {
        return [silent, what](const std::vector<Value>& args) -> Value {
            Value self = helpers::nativeSelfStack.back();
            if (!args[0].isString()) {
                if (silent) return self;
                JC2_THROW(TypeError, std::string(what) + "() key must be a string.");
            }
            const std::string& key = args[0].asString();
            if (self.isInstance()) {
                if (silent) self.asInstance()->discardProperty(key);
                else self.asInstance()->removeProperty(key);
                return self;
            }
            if (self.isObjType(ObjType::NAMESPACE)) {
                auto ns = static_cast<ObjNamespace*>(self.asObj());
                if (silent) ns->discardField(key);
                else ns->removeField(key);
                return self;
            }
            if (self.isClass()) {
                auto cls = static_cast<ObjClass*>(self.asObj());
                if (cls->is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen Class.");
                auto it = cls->properties.find(key);
                if (it == cls->properties.end() || !it->second.is_static || it->second.is_field_decl) {
                    if (silent) return self;
                    JC2_THROW(RuntimeError, "Static member '" + key + "' not found.");
                }
                if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot delete const property '" + key + "'.");
                cls->properties.erase(it);
                return self;
            }
            JC2_THROW(TypeError, std::string(what) + "() expects an Instance, Namespace, or Class.");
        };
    };
    auto removeMemberFn = removeMemberImpl(false, "remove");
    auto discardMemberFn = removeMemberImpl(true, "discard");
    auto clearMembersFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isInstance()) { self.asInstance()->clearProperties(); return self; }
        if (self.isObjType(ObjType::NAMESPACE)) {
            static_cast<ObjNamespace*>(self.asObj())->clearFields();
            return self;
        }
        JC2_THROW(TypeError, "clear() is not available on a Class.");
    };
    auto hasMemberFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isClass()) {
            if (!args[0].isString()) return Value(false);
            auto cls = static_cast<ObjClass*>(self.asObj());
            auto it = cls->properties.find(args[0].asString());
            return Value(it != cls->properties.end() && it->second.is_static && !it->second.is_local);
        }
        return hasFieldOfValue(self, args[0], "has");
    };

    regMethod(VM::activeVM->instanceProto, "fields", {}, fieldsFn);
    regMethod(VM::activeVM->instanceProto, "has", {"key"}, hasMemberFn);
    regMethod(VM::activeVM->instanceProto, "fieldInfo", {"key"}, fieldInfoFn);
    regMethod(VM::activeVM->instanceProto, "classDef", {}, classDefFn);
    regMethod(VM::activeVM->instanceProto, "superclass", {}, superclassFn);
    regMethod(VM::activeVM->instanceProto, "name", {}, nameFn);
    regMethod(VM::activeVM->instanceProto, "add", {"key", "value"}, addMemberFn);
    regMethod(VM::activeVM->instanceProto, "remove", {"key"}, removeMemberFn);
    regMethod(VM::activeVM->instanceProto, "discard", {"key"}, discardMemberFn);
    regMethod(VM::activeVM->instanceProto, "clear", {}, clearMembersFn);
    VM::activeVM->registerLenMethodOperation(regMethod(VM::activeVM->instanceProto, "len", {}, containerLenFn));

    regMethod(VM::activeVM->namespaceProto, "fields", {}, fieldsFn);
    regMethod(VM::activeVM->namespaceProto, "has", {"key"}, hasMemberFn);
    regMethod(VM::activeVM->namespaceProto, "fieldInfo", {"key"}, fieldInfoFn);
    regMethod(VM::activeVM->namespaceProto, "name", {}, nameFn);
    regMethod(VM::activeVM->namespaceProto, "add", {"key", "value"}, addMemberFn);
    regMethod(VM::activeVM->namespaceProto, "remove", {"key"}, removeMemberFn);
    regMethod(VM::activeVM->namespaceProto, "discard", {"key"}, discardMemberFn);
    regMethod(VM::activeVM->namespaceProto, "clear", {}, clearMembersFn);
    regMethod(VM::activeVM->namespaceProto, "len", {}, containerLenFn);

    regMethod(VM::activeVM->classProto, "fields", {}, fieldsFn);
    regMethod(VM::activeVM->classProto, "statics", {}, staticsFn);
    regMethod(VM::activeVM->classProto, "parent", {}, parentFn);
    regMethod(VM::activeVM->classProto, "has", {"key"}, hasMemberFn);
    regMethod(VM::activeVM->classProto, "fieldInfo", {"key"}, fieldInfoFn);
    regMethod(VM::activeVM->classProto, "name", {}, nameFn);
    regMethod(VM::activeVM->classProto, "add", {"key", "value"}, addMemberFn);
    regMethod(VM::activeVM->classProto, "remove", {"key"}, removeMemberFn);
    regMethod(VM::activeVM->classProto, "discard", {"key"}, discardMemberFn);
    regMethod(VM::activeVM->classProto, "len", {}, containerLenFn);

    regMethod(VM::activeVM->dictProto, "fields", {}, fieldsFn);
    regMethod(VM::activeVM->dictProto, "fieldInfo", {"key"}, fieldInfoFn);
}

// =================================================================
// format() + type()
// =================================================================

}  // namespace jc

