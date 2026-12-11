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

void BuiltinRegistry::registerSystemUtils() {
    regModule(sys_ns, "buildIndex", { 0 }, [](const std::vector<Value>&) -> Value { BigInt::buildFileIndex(); return Value::none(); }, {});
    regModule(sys_ns, "loadPrimes", { 0 }, [](const std::vector<Value>&) -> Value { BigInt::buildFileIndex(); return Value::none(); }, {});
    regModule(sys_ns, "mountPrimes", { 1 }, [](const std::vector<Value>& args) -> Value { if (!args[0].isString()) JC2_THROW(RuntimeError, "mountPrimes(\"path\") expects a string."); BigInt::setPrimeFilePath(args[0].asString()); return Value::none(); }, {"path"});
    regModule(sys_ns, "extendPrimes", { 1 }, [](const std::vector<Value>& args) -> Value { int64_t count = static_cast<int64_t>(std::round(args[0].asFloat())); if (count <= 0) JC2_THROW(RuntimeError, "count must be positive."); BigInt::extendPrimeTable(count); return Value::none(); }, {"n"});
    regModule(sys_ns, "convertPrimes", { 2 }, [](const std::vector<Value>& args) -> Value { if (!args[0].isString() || !args[1].isString()) JC2_THROW(TypeError, "convertPrimes() expects two strings (txtPath, binPath)."); BigInt::convertTxtToJCP1(helpers::safeResolvePath(args[0].asString()), helpers::safeResolvePath(args[1].asString())); return Value::none(); }, {"txtPath", "binPath"});
    regModule(sys_ns, "verifyPrimes", { 0 }, [](const std::vector<Value>&) -> Value { return Value(BigInt::verifyPrimeTable()); }, {});
    regModule(sys_ns, "sysinfo", { 0 }, [](const std::vector<Value>&) -> Value { std::cout << "--- Junk Calculator System Info ---\n" << "Prime DB: " << (BigInt::getPrimeFilePath().empty() ? "(Dynamic Computation)" : BigInt::getPrimeFilePath()) << "\n" << "Format:   " << (BigInt::getPrimeFilePath().empty() ? "None" : "JCP1 (Block-Differential)") << "\n" << "Mounted:  " << BigInt::totalPrimesInFile << " primes\n"; if (BigInt::totalPrimesInFile > 0) std::cout << "Max:      " << BigInt::largestPrimeInFile << "\n"; std::cout << "-----------------------------------" << std::endl; return Value::none(); }, {});

    regModule(sys_ns, "globals", { 0 }, [](const std::vector<Value>&) -> Value {
        if (!VM::activeVM) return Value::none();
        ObjDict* d = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(d);
        auto globals = VM::activeVM->getGlobals();
        for (const auto& [name, val] : globals) {
            if (name == "PI" || name == "E" || name == "i" || name == "I" || name == "ANS") continue;
            if (name.length() >= 2 && name.front() == '<' && name.back() == '>') continue;
            if (!VM::activeVM->getBuiltinValue(name).isNone()) continue;
            if (VM::activeVM->getNativeBuiltins().count(name)) continue;
            Value key(name);
            d->set(key, val);
        }
        return Value(d);
    }, {});

    auto astPosArg = [](const Value& v, const char* what) -> int {
        if (!v.isInt32() || v.asInt32() < 0) {
            JC2_THROW(TypeError, std::string("ast.") + what + " expects a non-negative int");
        }
        return v.asInt32();
    };

    regModuleDefault(ast_ns, "toNode", {"value", "line", "position"}, 2, [astPosArg](const std::vector<Value>& args) -> Value {
        int line = 0, position = 0;
        if (!args[1].isUninit()) line = astPosArg(args[1], "toNode line");
        if (!args[2].isUninit()) position = astPosArg(args[2], "toNode position");
        return ASTLiteralFromValue(args[0], line, position);
    });

    regModule(ast_ns, "toValue", { 1 }, [](const std::vector<Value>& args) -> Value {
        return ASTLiteralToValue(args[0]);
    }, {"node"});

    regModuleDefault(ast_ns, "gensym", {"prefix", "line", "position"}, 3, [astPosArg](const std::vector<Value>& args) -> Value {
        static uint64_t counter = 0;
        std::string prefix = "gensym";
        int line = 0, position = 0;
        if (!args[0].isUninit()) {
            if (!args[0].isString()) JC2_THROW(TypeError, "ast.gensym expects a string prefix");
            prefix = args[0].asString();
        }
        if (!args[1].isUninit()) line = astPosArg(args[1], "gensym line");
        if (!args[2].isUninit()) position = astPosArg(args[2], "gensym position");
        std::string uniqueName = prefix + "#" + std::to_string(counter++);

        auto clsVal = VM::activeVM->getBuiltinValue("ASTNode");
        if (!clsVal.isClass()) JC2_THROW(RuntimeError, "ASTNode class not found");

        ObjInstance* inst = GcHeap::get().allocate<ObjInstance>();
        GcObjGuard instGuard(inst);
        inst->classDef = static_cast<ObjClass*>(clsVal.asObj());
        inst->ownPut("type", Value("Variable"), false, false);
        inst->ownPut("line", Value::fromInt32(line), false, false);
        inst->ownPut("position", Value::fromInt32(position), false, false);
        inst->ownPut("name", Value(uniqueName), false, false);
        return Value(inst);
    });
    regModule(sys_ns, "gc", { 0 }, [](const std::vector<Value>&) -> Value {
        // 1. 清理符号表达式的弱引用池
        jc::SymExpr::cleanupPool();

        if (!VM::activeVM) return Value(0.0);

        // ★ 始终采用激进模式：先清掉 ANS 避免它充当隐形保护伞
        VM::activeVM->setGlobal("ANS", Value::none());

        // 收敛到不动点：一趟 sweep 收不干净（refCount 滞后 + finalize 两阶段），
        // 与 REPL 的 /gc 共用同一策略，避免两套口径。
        int freed = collectGarbageToFixedPoint();

        return Value::fromInt32(freed);
        }, {});

    reg("freeze", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::LIST)) {
            static_cast<ObjList*>(args[0].asObj())->is_frozen = true;
        } else if (args[0].isObjType(ObjType::DICT)) {
            static_cast<ObjDict*>(args[0].asObj())->is_frozen = true;
        } else if (args[0].isObjType(ObjType::SET)) {
            static_cast<ObjSet*>(args[0].asObj())->is_frozen = true;
        } else if (args[0].isInstance()) {
            args[0].asInstance()->is_frozen = true;
        } else if (args[0].isObjType(ObjType::NAMESPACE)) {
            static_cast<ObjNamespace*>(args[0].asObj())->is_frozen = true;
        } else if (args[0].isClass()) {
            // ★ 类也能冻结：is_frozen 是"可哈希"的前提，必须覆盖整个类
            //   （含 static 域），否则冻结之后仍能加改 static，用它做字典键就不成立。
            //   docs/OOP_MODEL_DESIGN.md §2.8。
            static_cast<ObjClass*>(args[0].asObj())->is_frozen = true;
        }
        return args[0];
        }, {"obj"});

    reg("isfrozen", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::LIST)) {
            return Value(static_cast<ObjList*>(args[0].asObj())->is_frozen);
        } else if (args[0].isObjType(ObjType::DICT)) {
            return Value(static_cast<ObjDict*>(args[0].asObj())->is_frozen);
        } else if (args[0].isObjType(ObjType::SET)) {
            return Value(static_cast<ObjSet*>(args[0].asObj())->is_frozen);
        } else if (args[0].isInstance()) {
            return Value(args[0].asInstance()->is_frozen);
        } else if (args[0].isObjType(ObjType::NAMESPACE)) {
            return Value(static_cast<ObjNamespace*>(args[0].asObj())->is_frozen);
        } else if (args[0].isClass()) {
            // ★ 类/trait 如实返回（trait 定义完成即 is_frozen，此前这里缺失分支而恒为 false）
            return Value(static_cast<ObjClass*>(args[0].asObj())->is_frozen);
        }
        return Value(false);
        }, {"obj"});

    reg("hash", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isHashable()) JC2_THROW(TypeError, "unhashable type.");
        size_t h = jc::ValueHasher{}(args[0]);
        return Value(BigInt(static_cast<int64_t>(h)));
        }, {"x"});

    regDefault("copy", {"obj", "freeze"}, 1, [](const std::vector<Value>& args) -> Value {
        // freeze 三态：none = 保留原冻结状态（默认），true = 强制冻结，false = 强制不冻结
        int freezeMode = 0; // 0 = none, 1 = freeze, 2 = unfreeze
        if (!args[1].isUninit() && args[1].isBool()) {
            freezeMode = args[1].truthy() ? 1 : 2;
        }
        auto setFrozen = [&](bool& frozen, bool srcFrozen) {
            if (freezeMode == 1) frozen = true;
            else if (freezeMode == 2) frozen = false;
            else frozen = srcFrozen;
        };
        std::map<const void*, Value> visited;
        std::function<Value(const Value&)> deepCopyExact = [&](const Value& v) -> Value {
            if (v.isObjType(ObjType::LIST)) {
                auto l = static_cast<ObjList*>(v.asObj());
                if (visited.count(l)) return visited[l];
                ObjList* newList = GcHeap::get().allocate<ObjList>();
                GcObjGuard guard(newList);
                Value newVal(newList);
                visited[l] = newVal;
                for (const auto& e : l->vec) {
                    newList->vec.push_back(deepCopyExact(e));
                }
                setFrozen(newList->is_frozen, l->is_frozen);
                return newVal;
            }
            if (v.isObjType(ObjType::DICT)) {
                auto d = static_cast<ObjDict*>(v.asObj());
                if (visited.count(d)) return visited[d];
                ObjDict* newDict = GcHeap::get().allocate<ObjDict>();
                GcObjGuard guard(newDict);
                Value newVal(newDict);
                visited[d] = newVal;
                for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& val = d->values[_i];
                    Value newK = deepCopyExact(k);
                    Value newV = deepCopyExact(val);
                    newDict->set(newK, newV);
                }
                setFrozen(newDict->is_frozen, d->is_frozen);
                return newVal;
            }
            if (v.isObjType(ObjType::SET)) {
                auto s = static_cast<ObjSet*>(v.asObj());
                if (visited.count(s)) return visited[s];
                ObjSet* newSet = GcHeap::get().allocate<ObjSet>();
                GcObjGuard guard(newSet);
                Value newVal(newSet);
                visited[s] = newVal;
                for (size_t _i = 0; _i < s->storageSize(); ++_i) { if (!s->isAlive(_i)) continue; const Value& val = s->keyAt(_i);
                    Value newV = deepCopyExact(val);
                    newSet->keys.insert(newV);
                }
                setFrozen(newSet->is_frozen, s->is_frozen);
                return newVal;
            }
            if (v.isInstance()) {
                auto inst = v.asInstance();
                if (visited.count(inst)) return visited[inst];
                ObjInstance* newInst = GcHeap::get().allocate<ObjInstance>();
                GcObjGuard guard(newInst);
                newInst->classDef = inst->classDef;
                newInst->nativeData = inst->nativeData;
                if (inst->c_nativeData) {
                    if (!inst->c_nativeClone) {
                        JC2_THROW(TypeError, "copy(): native instance of '" +
                            (inst->classDef ? inst->classDef->name : std::string("unknown")) +
                            "' does not support deep copy.");
                    }
                    void* cloned = inst->c_nativeClone(inst->c_nativeData);
                    if (!cloned) {
                        JC2_THROW(RuntimeError, "copy(): native clone failed.");
                    }
                    newInst->c_nativeData = cloned;
                    newInst->c_nativeDtor = inst->c_nativeDtor;
                    newInst->c_nativeClone = inst->c_nativeClone;
                }
                Value newVal(newInst);
                visited[inst] = newVal;
                inst->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
                newInst->ownPut(k, deepCopyExact(prop.val), prop.is_const, prop.is_local);
            });
                setFrozen(newInst->is_frozen, inst->is_frozen);
                return newVal;
            }
            if (v.isObjType(ObjType::NAMESPACE)) {
                auto ns = static_cast<ObjNamespace*>(v.asObj());
                if (visited.count(ns)) return visited[ns];
                ObjNamespace* newNs = GcHeap::get().allocate<ObjNamespace>();
                GcObjGuard guard(newNs);
                newNs->name = ns->name;
                Value newVal(newNs);
                visited[ns] = newVal;
                for (const auto& [k, field] : ns->fields) {
                    auto uv = GcHeap::get().allocate<ObjUpVal>();
                    uv->closed = deepCopyExact(*(field.upval->location));
                    uv->location = &uv->closed;
                    newNs->fields[k] = { uv, field.isConst };
                }
                setFrozen(newNs->is_frozen, ns->is_frozen);
                return newVal;
            }
            if (!v.isObj()) return v;
            switch (v.asObj()->type) {
                case ObjType::STRING:
                case ObjType::BIGINT:
                case ObjType::FRACTION:
                case ObjType::COMPLEX:
                case ObjType::REAL_MATRIX:
                case ObjType::COMPLEX_MATRIX:
                case ObjType::SYM_MATRIX:
                case ObjType::SYMBOLIC:
                case ObjType::CLOSURE:
                case ObjType::CLASS:
                case ObjType::TYPE_DEF:
                case ObjType::SLICE:
                case ObjType::TASK:
                    return v;
                case ObjType::UPVALUE:
                case ObjType::SUPER_PROXY:
                case ObjType::SPREAD:
                    JC2_THROW(InternalError, "copy(): internal value '" + v.typeName() + "' cannot be copied.");
                default:
                    JC2_THROW(InternalError, "copy(): unsupported object type '" + v.typeName() + "'.");
            }
        };
        return deepCopyExact(args[0]);
        }, "", {}, "", 0, {}, {}, TypeSig::sameAs(0));

    regModule(sys_ns, "symconfig", { 0 }, [](const std::vector<Value>&) -> Value {
        ObjDict* d = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(d);
        auto setField = [&](const std::string& k, Value v) {
            Value key(k);
            d->set(key, v);
        };
        setField("maxExpandTerms", Value(BigInt(SymConfig::maxExpandTerms)));
        setField("maxAstNodes", Value::fromInt32(SymConfig::maxAstNodes));
        setField("maxIterations", Value::fromInt32(SymConfig::maxIterations));
        setField("maxDepth", Value::fromInt32(SymConfig::maxDepth));
        setField("maxEigvecDim", Value::fromInt32(SymConfig::maxEigvecDim));
        setField("debugIntegration", Value(SymConfig::debugIntegration));
        return Value(d);
        }, {});

    regModuleDefault(sys_ns, "setSymConfig", {"config"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isString() && args[0].asString() == "default") {
            SymConfig::maxExpandTerms = 2000;
            SymConfig::maxAstNodes = 30000;
            SymConfig::maxIterations = 200;
            SymConfig::maxDepth = 6;
            SymConfig::maxEigvecDim = 4;
            SymConfig::debugIntegration = false;
            return Value::none();
        }
        if (!args[0].isObjType(ObjType::DICT)) {
            JC2_THROW(TypeError, "setSymConfig() expects a Dict or \"default\".");
        }
        auto d = static_cast<ObjDict*>(args[0].asObj());
        auto getField = [&](const std::string& k) -> Value* {
            auto it = d->keyMap.find(Value(k));
            if (it != d->keyMap.end()) return &d->values[it->second];
            return nullptr;
        };
        if (auto v = getField("maxExpandTerms")) SymConfig::maxExpandTerms = static_cast<int64_t>(v->asFloat());
        if (auto v = getField("maxAstNodes")) SymConfig::maxAstNodes = static_cast<int>(v->asFloat());
        if (auto v = getField("maxIterations")) SymConfig::maxIterations = static_cast<int>(v->asFloat());
        if (auto v = getField("maxDepth")) SymConfig::maxDepth = static_cast<int>(v->asFloat());
        if (auto v = getField("maxEigvecDim")) SymConfig::maxEigvecDim = static_cast<int>(v->asFloat());
        if (auto v = getField("debugIntegration")) {
            if (!v->isBool()) JC2_THROW(TypeError, "symconfig debugIntegration must be a bool.");
            SymConfig::debugIntegration = v->asBool();
        }
        return Value::none();
        });

    regModuleDefault(sys_ns, "setSymLimit", {"key", "value"}, 1, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString())
            JC2_THROW(TypeError, "setSymLimit() expects a string key.");
        std::string key = args[0].asString();

        if (args[1].isUninit()) {
            if (key == "default") {
                SymConfig::maxExpandTerms = 2000;
                SymConfig::maxAstNodes = 30000;
                SymConfig::maxIterations = 200;
                SymConfig::maxDepth = 6;
                SymConfig::maxEigvecDim = 4;
                SymConfig::debugIntegration = false;
                return Value::none();
            }
            JC2_THROW(RuntimeError, "setSymLimit() expects 2 arguments unless resetting with \"default\".");
        }

        if (args[1].isString() && args[1].asString() == "default") {
            if (key == "maxExpandTerms") SymConfig::maxExpandTerms = 5000;
            else if (key == "maxAstNodes") SymConfig::maxAstNodes = 50000;
            else if (key == "maxIterations") SymConfig::maxIterations = 1000;
            else if (key == "maxDepth") SymConfig::maxDepth = 20;
            else if (key == "maxEigvecDim") SymConfig::maxEigvecDim = 4;
            else if (key == "debugIntegration") SymConfig::debugIntegration = false;
            else JC2_THROW(RuntimeError, "Unknown SymConfig key '" + key + "'.");
            return Value::none();
        }

        if (key == "debugIntegration") {
            if (!args[1].isBool()) JC2_THROW(TypeError, "symconfig debugIntegration must be a bool.");
            SymConfig::debugIntegration = args[1].asBool();
            return Value::none();
        }

        double val = args[1].asFloat();
        if (key == "maxExpandTerms") SymConfig::maxExpandTerms = static_cast<int64_t>(val);
        else if (key == "maxAstNodes") SymConfig::maxAstNodes = static_cast<int>(val);
        else if (key == "maxIterations") SymConfig::maxIterations = static_cast<int>(val);
        else if (key == "maxDepth") SymConfig::maxDepth = static_cast<int>(val);
        else if (key == "maxEigvecDim") SymConfig::maxEigvecDim = static_cast<int>(val);
        else JC2_THROW(RuntimeError, "Unknown SymConfig key '" + key + "'.");
        return Value::none();
        });

    regModule(sys_ns, "registerHelp", { 2 }, [](const std::vector<Value>& args) -> Value {
        std::string path = helpPathArg(args[0]);
        if (!args[1].isString())
            JC2_THROW(TypeError, "registerHelp expects a text string.");
        HelpRouter::registerText(path, args[1].asString());
        return Value::none();
        }, {"path", "text"});

    regModule(sys_ns, "registerEntry", { 2 }, [](const std::vector<Value>& args) -> Value {
        std::string path = helpPathArg(args[0]);
        if (!args[1].isObjType(ObjType::DICT))
            JC2_THROW(TypeError, "registerEntry expects a spec dict.");
        static const std::set<std::string> allowed = {
            "kind", "title", "summary", "signature", "desc", "examples", "aliases", "see_also"
        };
        for (const auto& [k, v] : static_cast<ObjDict*>(args[1].asObj())->entries()) {
            if (!k.isString() || !allowed.count(k.asString()))
                JC2_THROW(TypeError, "Unknown help field: '" + (k.isString() ? k.asString() : k.toRepr()) + "'");
        }
        HelpRouter::DynEntry e;
        e.path = path;
        Value v = helpDictGet(args[1], "kind");
        if (!v.isNone()) {
            e.kind = helpStringArg(v, "kind");
            static const std::set<std::string> kinds = {
                "entry", "function", "method", "class", "topic", "keyword", "dunder"
            };
            if (!kinds.count(e.kind))
                JC2_THROW(TypeError, "Invalid help kind: '" + e.kind + "'");
        }
        v = helpDictGet(args[1], "title");
        if (!v.isNone()) e.title = helpStringArg(v, "title");
        v = helpDictGet(args[1], "summary");
        if (!v.isNone()) e.summary = helpStringArg(v, "summary");
        v = helpDictGet(args[1], "signature");
        if (!v.isNone()) e.signature = helpStringArg(v, "signature");
        e.desc = helpDescValue(helpDictGet(args[1], "desc"));
        e.examples = helpStringList(helpDictGet(args[1], "examples"), "examples");
        e.aliases = helpStringList(helpDictGet(args[1], "aliases"), "aliases");
        e.seeAlso = helpStringList(helpDictGet(args[1], "see_also"), "see_also");
        HelpRouter::registerEntry(e);
        return Value::none();
        }, {"path", "spec"});

    regModule(sys_ns, "registerDirectory", { 2 }, [](const std::vector<Value>& args) -> Value {
        std::string path = helpPathArg(args[0]);
        if (!args[1].isObjType(ObjType::DICT))
            JC2_THROW(TypeError, "registerDirectory expects a spec dict.");
        static const std::set<std::string> allowed = { "title", "summary", "order" };
        for (const auto& [k, v] : static_cast<ObjDict*>(args[1].asObj())->entries()) {
            if (!k.isString() || !allowed.count(k.asString()))
                JC2_THROW(TypeError, "Unknown help field: '" + (k.isString() ? k.asString() : k.toRepr()) + "'");
        }
        Value v = helpDictGet(args[1], "title");
        std::string title = v.isNone() ? "" : helpStringArg(v, "title");
        v = helpDictGet(args[1], "summary");
        std::string summary = v.isNone() ? "" : helpStringArg(v, "summary");
        auto order = helpStringList(helpDictGet(args[1], "order"), "order");
        HelpRouter::registerDirectory(path, title, summary, order);
        return Value::none();
        }, {"path", "spec"});

    regModule(sys_ns, "unregisterHelp", { 1 }, [](const std::vector<Value>& args) -> Value {
        std::string path = helpPathArg(args[0]);
        return Value(HelpRouter::unregisterHelp(path));
        }, {"path"});

    regModuleDefault(sys_ns, "helpPaths", {"prefix"}, 1, [](const std::vector<Value>& args) -> Value {
        std::string prefix;
        if (!args[0].isUninit()) {
            if (!args[0].isString())
                JC2_THROW(TypeError, "helpPaths expects a prefix string.");
            prefix = args[0].asString();
        }
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (const auto& p : HelpRouter::helpPaths(prefix)) {
            L->vec.push_back(Value(p));
        }
        return Value(L);
        });
    // ★ 暴露给用户的原生 help() 内置函数
    regDefault("help", {"topic"}, 1, [](const std::vector<Value>& args) -> Value {
        if (args[0].isUninit()) {
            return Value(jc::HelpRouter::helpText(""));
        }

        if (!args[0].isString())
            JC2_THROW(TypeError, "help() expects a string topic.");

        std::string topic = args[0].asString();
        return Value(jc::HelpRouter::helpText(topic));
        });
}

// =================================================================
// [15] 控制流辅助（无状态部分）
// =================================================================
void BuiltinRegistry::registerControlFlow() {
    reg("print", {}, [](const std::vector<Value>& args) -> Value {
        // ★ 统一调用约定：args = [rest_list, sep, end]（sep/end 未传为 uninit）
        const std::vector<Value>* items = nullptr;
        if (args.size() > 0 && args[0].isObjType(ObjType::LIST)) {
            items = &static_cast<ObjList*>(args[0].asObj())->vec;
        }
        std::string sep = (args.size() > 1 && !args[1].isUninit()) ? args[1].asString() : " ";
        std::string end = (args.size() > 2 && !args[2].isUninit()) ? args[2].asString() : "\n";
        if (items) {
            for (size_t i = 0; i < items->size(); ++i) {
                if (i > 0) std::cout << sep;
                const Value& v = (*items)[i];

                std::cout << v;
            }
        }
        std::cout << end << std::flush; return Value::none();
        }, {}, "args", {"sep", "end"}, "", 2, {"\" \"", "\"\\n\""});
    reg("not", { 1 }, [](const std::vector<Value>& args) -> Value { return Value(!args[0].truthy()); }, {"x"});
    reg("and", { 2 }, [](const std::vector<Value>& args) -> Value { return Value(args[0].truthy() && args[1].truthy()); }, {"a", "b"});
    reg("or", { 2 }, [](const std::vector<Value>& args) -> Value { return Value(args[0].truthy() || args[1].truthy()); }, {"a", "b"});

    regDefault("seq", {"start", "end", "step"}, 1, [](const std::vector<Value>& args) -> Value {
        double start = args[0].asFloat();
        double end = args[1].asFloat();
        double step = args[2].isUninit()
            ? (start <= end ? 1.0 : -1.0)
            : args[2].asFloat();
        if (step == 0.0) JC2_THROW(MathError, "Step cannot be zero.");
        std::vector<double> vals;
        if (step>0) { for (double v=start; v<=end+Tol::EPS*100; v+=step) { jc::checkInterrupt(); vals.push_back(v); } }
        else { for (double v=start; v>=end-Tol::EPS*100; v+=step) { jc::checkInterrupt(); vals.push_back(v); } }
        if (vals.empty()) JC2_THROW(MathError, "seq() produced empty sequence.");
        return Value(RealMatrix(static_cast<int>(vals.size()), 1, vals));
    });

    reg("error", { 1 }, [](const std::vector<Value>& args) -> Value {
        std::string msg;
        if (args[0].isString()) msg = args[0].asString();
        else { std::ostringstream oss; oss << args[0]; msg = oss.str(); }
        throw ErrorSignal{ msg };
    }, {"msg"});
    regDefault("input", {"prompt"}, 1, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isUninit()) { if (args[0].isString()) std::cout << args[0].asString(); else std::cout << args[0]; std::cout << std::flush; }
        std::string line;
        if (!std::getline(std::cin, line)) JC2_THROW(IOError, "Failed to read input.");
        return Value(line);
    });
    regModule(sys_ns, "clock", { 0 }, [](const std::vector<Value>&) -> Value {
        auto now = std::chrono::high_resolution_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
        return Value(static_cast<double>(ms) / 1e6);
    }, {});
    regModule(sys_ns, "sleep", { 1 }, [](const std::vector<Value>& args) -> Value {
        int ms = static_cast<int>(std::round(args[0].asFloat() * 1000));
        if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return Value::none();
    }, {"seconds"});
    regModule(sys_ns, "args", { 0 }, [](const std::vector<Value>&) -> Value {
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (const auto& a : jc::g_scriptArgs) L->vec.push_back(Value(a));
        return Value(L);
    }, {});
    regModuleDefault(sys_ns, "exit", {"code"}, 1, [](const std::vector<Value>& args) -> Value {
        int code = 0;
        if (!args[0].isUninit()) {
            if (!args[0].isNumber()) {
                JC2_THROW(TypeError, "exit() expects an integer code.");
            }
            code = static_cast<int>(args[0].asFloat());
        }
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(code);
    });
    regModuleDefault(sys_ns, "getenv", {"name", "default"}, 1, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "getenv() expects a string name.");
        const std::string name = args[0].asString();
#ifdef _WIN32
        char* buf = nullptr; size_t len = 0;
        if (_dupenv_s(&buf, &len, name.c_str()) == 0 && buf) {
            std::string out(buf);
            std::free(buf);
            return Value(out);
        }
#else
        if (const char* v = std::getenv(name.c_str())) return Value(std::string(v));
#endif
        if (args.size() > 1 && !args[1].isUninit()) return args[1];
        return Value::none();
    });
    regModule(sys_ns, "setenv", { 2 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString() || !args[1].isString()) JC2_THROW(TypeError, "setenv() expects two strings.");
#ifdef _WIN32
        if (_putenv_s(args[0].asString().c_str(), args[1].asString().c_str()) != 0)
#else
        if (setenv(args[0].asString().c_str(), args[1].asString().c_str(), 1) != 0)
#endif
            JC2_THROW(IOError, "Failed to set environment variable.");
        return Value::none();
    }, {"name", "value"});
    regModule(sys_ns, "cwd", { 0 }, [](const std::vector<Value>&) -> Value {
        std::error_code ec;
        auto dir = std::filesystem::current_path(ec);
        if (ec) JC2_THROW(IOError, "Failed to read the current directory.");
        return Value(dir.string());
    }, {});
    regModule(sys_ns, "chdir", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "chdir() expects a path string.");
        std::error_code ec;
        std::filesystem::current_path(args[0].asString(), ec);
        if (ec) JC2_THROW(IOError, "Failed to change directory: " + args[0].asString());
        return Value::none();
    }, {"path"});
    regModule(sys_ns, "version", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(std::string(jc::VERSION));
    }, {});
    regModule(sys_ns, "platform", { 0 }, [](const std::vector<Value>&) -> Value {
#if defined(_WIN32)
        return Value(std::string("windows"));
#elif defined(__APPLE__)
        return Value(std::string("macos"));
#else
        return Value(std::string("linux"));
#endif
    }, {});
    regModule(sys_ns, "loadedModules", { 0 }, [](const std::vector<Value>&) -> Value {
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (const auto& name : VM::activeVM->getImportedModuleNames()) L->vec.push_back(Value(name));
        return Value(L);
    }, {});
    regModule(sys_ns, "gcStats", { 0 }, [](const std::vector<Value>&) -> Value {
        ObjDict* d = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(d);
        d->set(Value(std::string("objects")), Value::fromInt32(static_cast<int32_t>(GcHeap::get().trackedCount())));
        d->set(Value(std::string("threshold")), Value::fromInt32(static_cast<int32_t>(GcHeap::get().threshold())));
        d->set(Value(std::string("allocations")), Value::fromInt32(static_cast<int32_t>(GcHeap::get().allocsSinceGc())));
        return Value(d);
    }, {});
    regModule(sys_ns, "monotonic", { 0 }, [](const std::vector<Value>&) -> Value {
        auto now = std::chrono::steady_clock::now();
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        return Value(static_cast<double>(ns) / 1e9);
    }, {});
    regModule(sys_ns, "highlight", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "highlight() expects a string.");
        return Value(jc::highlightCode(args[0].asString()));
    }, {"code"});
    regModule(sys_ns, "color", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "color() expects \"on\" or \"off\".");
        std::string arg = args[0].asString();
        if (arg=="on") jc::colorsEnabled = true; else if (arg=="off") jc::colorsEnabled = false;
        else JC2_THROW(RuntimeError, "color() expects \"on\" or \"off\".");
        return Value::none();
    }, {"state"});
}

// =================================================================
// [16] 字符串
// =================================================================

}  // namespace jc
