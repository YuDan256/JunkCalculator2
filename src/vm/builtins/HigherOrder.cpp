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

void BuiltinRegistry::registerHigherOrder() {

    auto applyCore = [this](const Value& argList, const Value& f) -> Value {
        ObjList* unpackedList = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(unpackedList);

        // ★ 与位置解包共用同一套展开协议（list/set/matrix/string + __unpack__），不再走 __iter__
        if (!helpers::spreadPositional(argList, unpackedList->vec)) {
            JC2_THROW(TypeError, "apply() expects a list, set, matrix, string, or an instance with __unpack__().");
        }

        return safeCallValue(f, unpackedList->vec);
    };

    auto applyFn = [applyCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return applyCore(self, args[0]);
    };
    VM::activeVM->registerApplyOperation(regMethod(VM::activeVM->listProto, "apply", {"f"}, applyFn));
    VM::activeVM->registerApplyOperation(regMethod(VM::activeVM->matrixProto, "apply", {"f"}, applyFn));
    VM::activeVM->registerApplyOperation(regMethod(VM::activeVM->setProto, "apply", {"f"}, applyFn));

    auto mapCore = [this](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "map() requires a single-parameter function.");

        Value iterable = argList;
        if (iterable.isObjType(ObjType::SET)) {
            ObjSet* setResult = GcHeap::get().allocate<ObjSet>();
            GcObjGuard setGuard(setResult);
            for (const auto& e : static_cast<ObjSet*>(iterable.asObj())->entries()) {
                jc::checkInterrupt();
                setResult->add(safeCallValue(f, { e }));
            }
            return Value(setResult);
        }

        ObjList* result = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(result);
        if (iterable.isString()) {
            ObjString* objStr = iterable.asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char ch : str) {
                    jc::checkInterrupt();
                    result->vec.push_back(safeCallValue(f, { Value(std::string(1, ch)) }));
                }
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) {
                    jc::checkInterrupt();
                    result->vec.push_back(safeCallValue(f, { Value(utf8::substring(str, i, 1, false)) }));
                }
            }
            return Value(result);
        }

        if (iterable.isObjType(ObjType::LIST)) {
            ObjList* listResult = GcHeap::get().allocate<ObjList>();
            GcObjGuard listGuard(listResult);
            for (const auto& e : static_cast<ObjList*>(iterable.asObj())->vec) {
                jc::checkInterrupt();
                listResult->vec.push_back(safeCallValue(f, { e }));
            }
            return Value(listResult);
        } else if (iterable.isObjType(ObjType::REAL_MATRIX) || iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
            int rows = 1, cols = 1;
            std::vector<Value> flatVals;
            if (iterable.isObjType(ObjType::REAL_MATRIX)) {
                auto& m = static_cast<ObjRealMatrix*>(iterable.asObj())->mat;
                rows = m.getRows(); cols = m.getCols();
                for (auto d : m.rawData()) flatVals.push_back(Value(d));
            } else if (iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
                auto& m = static_cast<ObjComplexMatrix*>(iterable.asObj())->mat;
                rows = m.getRows(); cols = m.getCols();
                for (auto c : m.rawData()) flatVals.push_back(Value(c));
            }

            ObjList* fallback = GcHeap::get().allocate<ObjList>();
            GcObjGuard fallbackGuard(fallback);
            bool typeConflict = false;
            bool hasComp = false;
            std::vector<double> rd; std::vector<Complex> rc;

            for (size_t i = 0; i < flatVals.size(); ++i) {
                jc::checkInterrupt();
                Value y = safeCallValue(f, { flatVals[i] });
                if (i == 0) {
                    if (y.isComplex()) hasComp = true;
                    else if (!y.isNumber() && !y.isBigInt() && !y.isObjType(ObjType::FRACTION)) typeConflict = true;
                }
                if (typeConflict) { fallback->vec.push_back(y); }
                else if (hasComp) {
                    try { rc.push_back(y.asComplex()); }
                    catch (...) { typeConflict = true; fallback->vec.clear(); for (auto r : rc) fallback->vec.push_back(Value(r)); fallback->vec.push_back(y); }
                }
                else {
                    try { rd.push_back(y.asFloat()); }
                    catch (...) {
                        try { rc.clear(); for (auto d : rd) rc.push_back(Complex(d)); rc.push_back(y.asComplex()); hasComp = true; }
                        catch (...) { typeConflict = true; fallback->vec.clear(); for (auto d : rd) fallback->vec.push_back(Value(d)); fallback->vec.push_back(y); }
                    }
                }
            }

            if (typeConflict) {
                for (size_t i = fallback->vec.size(); i < flatVals.size(); ++i) {
                    jc::checkInterrupt();
                    fallback->vec.push_back(safeCallValue(f, { flatVals[i] }));
                }
                return Value(fallback);
            }
            if (hasComp) return Value(ComplexMatrix(rows, cols, rc));
            return Value(RealMatrix(rows, cols, rd));
        }
        JC2_THROW(TypeError, "map() expects a vector/matrix/list.");
    };

    auto mapFn = [mapCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return mapCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "map", {"f"}, mapFn), 0);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "map", {"f"}, mapFn), 0);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "map", {"f"}, mapFn), 0);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "map", {"f"}, mapFn), 0);

    auto filterCore = [this](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "filter() requires a single-parameter function.");

        Value iterable = argList;
        // ★ 字符串：过滤结果仍是字符串（与 reverse 一致的字符串语义）。
        //   必须放在通用迭代路径之前。
        if (iterable.isString()) {
            ObjString* objStr = iterable.asObjString();
            const std::string& str = objStr->str;
            std::string kept;
            if (objStr->isAscii) {
                for (char ch : str) {
                    Value cv(std::string(1, ch));
                    GcValueGuard cvGuard(cv);
                    if (safeCallValue(f, { cv }).truthy()) kept.push_back(ch);
                }
            } else {
                size_t len = objStr->charLength;
                for (size_t ci = 0; ci < len; ++ci) {
                    std::string cs = utf8::substring(str, ci, 1, false);
                    Value cv(cs);
                    GcValueGuard cvGuard(cv);
                    if (safeCallValue(f, { cv }).truthy()) kept += cs;
                }
            }
            return Value(kept);
        }
        if (iterable.isObjType(ObjType::SET)) {
            ObjSet* setResult = GcHeap::get().allocate<ObjSet>();
            GcObjGuard setGuard(setResult);
            for (const auto& e : static_cast<ObjSet*>(iterable.asObj())->entries()) {
                jc::checkInterrupt();
                if (safeCallValue(f, { e }).truthy()) setResult->add(e);
            }
            return Value(setResult);
        }

        ObjList* result = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(result);
        if (iterable.isObjType(ObjType::LIST)) {
            ObjList* listResult = GcHeap::get().allocate<ObjList>();
            GcObjGuard listGuard(listResult);
            for (const auto& e : static_cast<ObjList*>(iterable.asObj())->vec) {
                jc::checkInterrupt();
                if (safeCallValue(f, { e }).truthy()) listResult->vec.push_back(e);
            }
            return Value(listResult);
        } else if (iterable.isObjType(ObjType::REAL_MATRIX)) {
            std::vector<double> matResult;
            for (const auto& x : static_cast<ObjRealMatrix*>(iterable.asObj())->mat.rawData()) {
                jc::checkInterrupt();
                if (safeCallValue(f, { Value(x) }).truthy()) matResult.push_back(x);
            }
            int n = static_cast<int>(matResult.size());
            if (n == 0) return Value(RealMatrix(1, 0));
            return Value(RealMatrix(1, n, matResult));
        } else if (iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
            std::vector<Complex> matResult;
            for (const auto& x : static_cast<ObjComplexMatrix*>(iterable.asObj())->mat.rawData()) {
                jc::checkInterrupt();
                if (safeCallValue(f, { Value(x) }).truthy()) matResult.push_back(x);
            }
            int n = static_cast<int>(matResult.size());
            if (n == 0) return Value(ComplexMatrix(1, 0));
            return Value(ComplexMatrix(1, n, matResult));
        }
        JC2_THROW(TypeError, "filter() expects a vector/matrix/list.");
    };

    auto filterFn = [filterCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return filterCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "filter", {"f"}, filterFn), 1);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "filter", {"f"}, filterFn), 1);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "filter", {"f"}, filterFn), 1);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "filter", {"f"}, filterFn), 1);

    auto reduceCore = [this](const Value& argList, const Value& f, const Value& initVal) -> Value {
        if (!callableAcceptsArgCount(f, 2)) JC2_THROW(RuntimeError, "reduce() requires a two-parameter function.");

        Value iterable = argList;
        Value acc;
        bool first = true;
        if (!initVal.isNone()) { acc = initVal; first = false; }
        GcValueGuard guard(acc);

        if (iterable.isString()) {
            ObjString* objStr = iterable.asObjString();
            const std::string& str = objStr->str;
            auto step = [&](const Value& nextVal) {
                jc::checkInterrupt();
                if (first) { acc = nextVal; first = false; }
                else acc = safeCallValue(f, { acc, nextVal });
            };
            if (objStr->isAscii) {
                for (char ch : str) step(Value(std::string(1, ch)));
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) step(Value(utf8::substring(str, i, 1, false)));
            }
            if (first) JC2_THROW(RuntimeError, "reduce() on empty.");
            return acc;
        }

        if (iterable.isObjType(ObjType::SET)) {
            auto s = static_cast<ObjSet*>(iterable.asObj());
            Value setAcc; size_t startIdx = 0;
            bool haveAcc = !initVal.isNone();
            if (haveAcc) {
                setAcc = initVal;
            } else {
                for (size_t i = 0; i < s->storageSize(); ++i) {
                    if (!s->isAlive(i)) continue;
                    setAcc = s->keyAt(i);
                    startIdx = i + 1;
                    haveAcc = true;
                    break;
                }
                if (!haveAcc) JC2_THROW(RuntimeError, "reduce() on empty.");
            }
            GcValueGuard setGuard(setAcc);
            for (size_t i = startIdx; i < s->storageSize(); ++i) {
                if (!s->isAlive(i)) continue;
                jc::checkInterrupt();
                setAcc = safeCallValue(f, { setAcc, s->keyAt(i) });
            }
            return setAcc;
        } else if (iterable.isObjType(ObjType::LIST)) {
            auto l = static_cast<ObjList*>(iterable.asObj());
            Value listAcc; size_t startIdx = 0;
            if (!initVal.isNone()) { listAcc = initVal; }
            else { if (l->vec.empty()) JC2_THROW(RuntimeError, "reduce() on empty."); listAcc = l->vec[0]; startIdx = 1; }
            GcValueGuard listGuard(listAcc);
            for (size_t i = startIdx; i < l->vec.size(); ++i) {
                jc::checkInterrupt();
                listAcc = safeCallValue(f, { listAcc, l->vec[i] });
            }
            return listAcc;
        } else if (iterable.isObjType(ObjType::REAL_MATRIX) || iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
            std::vector<Value> flatVals;
            if (iterable.isObjType(ObjType::REAL_MATRIX)) {
                for (auto d : static_cast<ObjRealMatrix*>(iterable.asObj())->mat.rawData()) flatVals.push_back(Value(d));
            } else if (iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
                for (auto c : static_cast<ObjComplexMatrix*>(iterable.asObj())->mat.rawData()) flatVals.push_back(Value(c));
            }
            Value matAcc; size_t startIdx = 0;
            if (!initVal.isNone()) { matAcc = initVal; }
            else { if (flatVals.empty()) JC2_THROW(RuntimeError, "reduce() on empty."); matAcc = flatVals[0]; startIdx = 1; }
            GcValueGuard matGuard(matAcc);
            for (size_t i = startIdx; i < flatVals.size(); ++i) {
                jc::checkInterrupt();
                matAcc = safeCallValue(f, { matAcc, flatVals[i] });
            }
            return matAcc;
        }
        JC2_THROW(TypeError, "reduce() expects a vector/matrix/list.");
    };

    auto reduceFn = [reduceCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value initVal = !args[1].isUninit() ? args[1] : Value::none();
        return reduceCore(self, args[0], initVal);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "reduce", {"f", "init"}, reduceFn, 1), 5);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "reduce", {"f", "init"}, reduceFn, 1), 5);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "reduce", {"f", "init"}, reduceFn, 1), 5);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "reduce", {"f", "init"}, reduceFn, 1), 5);

    auto iterateAndCheck = [this](const Value& argList, const Value& f, auto checkFn) -> Value {
        Value iterable = argList;
        bool found = false;
        if (iterable.isString()) {
            ObjString* objStr = iterable.asObjString();
            const std::string& str = objStr->str;
            auto check = [&](const Value& v) {
                jc::checkInterrupt();
                if (checkFn(safeCallValue(f, { v }).truthy())) { found = true; return false; }
                return true;
            };
            if (objStr->isAscii) {
                for (char ch : str) if (!check(Value(std::string(1, ch)))) break;
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) if (!check(Value(utf8::substring(str, i, 1, false)))) break;
            }
            return Value(found);
        }
        if (iterable.isObjType(ObjType::LIST)) {
            for (const auto& e : static_cast<ObjList*>(iterable.asObj())->vec) {
                jc::checkInterrupt();
                if (checkFn(safeCallValue(f, { e }).truthy())) return Value(true);
            }
        } else if (iterable.isObjType(ObjType::REAL_MATRIX)) {
            for (const auto& x : static_cast<ObjRealMatrix*>(iterable.asObj())->mat.rawData()) {
                jc::checkInterrupt();
                if (checkFn(safeCallValue(f, { Value(x) }).truthy())) return Value(true);
            }
        } else if (iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
            for (const auto& x : static_cast<ObjComplexMatrix*>(iterable.asObj())->mat.rawData()) {
                jc::checkInterrupt();
                if (checkFn(safeCallValue(f, { Value(x) }).truthy())) return Value(true);
            }
        } else if (iterable.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(iterable.asObj())->entries()) {
                jc::checkInterrupt();
                if (checkFn(safeCallValue(f, { e }).truthy())) return Value(true);
            }
        } else {
            JC2_THROW(TypeError, "expects a vector/list.");
        }
        return Value(false);
    };

    auto anyCore = [iterateAndCheck](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "any() requires a single-parameter function.");
        return iterateAndCheck(argList, f, [](bool res) { return res; });
    };

    auto anyFn = [anyCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return anyCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "any", {"f"}, anyFn), 2);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "any", {"f"}, anyFn), 2);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "any", {"f"}, anyFn), 2);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "any", {"f"}, anyFn), 2);

    auto allCore = [iterateAndCheck](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "all() requires a single-parameter function.");
        Value res = iterateAndCheck(argList, f, [](bool res) { return !res; });
        return Value(!res.asBool());
    };

    auto allFn = [allCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return allCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "all", {"f"}, allFn), 3);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "all", {"f"}, allFn), 3);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "all", {"f"}, allFn), 3);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "all", {"f"}, allFn), 3);

    auto countIfCore = [](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "countIf() requires a single-parameter function.");
        int c = 0;
        if (argList.isString()) {
            ObjString* objStr = argList.asObjString();
            const std::string& str = objStr->str;
            auto check = [&](const Value& v) {
                jc::checkInterrupt();
                if (safeCallValue(f, { v }).truthy()) c++;
            };
            if (objStr->isAscii) {
                for (char ch : str) check(Value(std::string(1, ch)));
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) check(Value(utf8::substring(str, i, 1, false)));
            }
            return Value::fromInt32(c);
        }
        if (argList.isObjType(ObjType::LIST)) {
            for (const auto& e : static_cast<ObjList*>(argList.asObj())->vec) { jc::checkInterrupt(); if (safeCallValue(f, { e }).truthy()) c++; }
        } else if (argList.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(argList.asObj())->entries()) { jc::checkInterrupt(); if (safeCallValue(f, { e }).truthy()) c++; }
        } else if (argList.isObjType(ObjType::REAL_MATRIX)) {
            for (const auto& x : static_cast<ObjRealMatrix*>(argList.asObj())->mat.rawData()) { jc::checkInterrupt(); if (safeCallValue(f, { Value(x) }).truthy()) c++; }
        } else if (argList.isObjType(ObjType::COMPLEX_MATRIX)) {
            for (const auto& x : static_cast<ObjComplexMatrix*>(argList.asObj())->mat.rawData()) { jc::checkInterrupt(); if (safeCallValue(f, { Value(x) }).truthy()) c++; }
        } else {
            JC2_THROW(TypeError, "countIf() expects a vector/list.");
        }
        return Value::fromInt32(c);
    };

    auto countIfFn = [countIfCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return countIfCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->listProto, "countIf", {"f"}, countIfFn), 4);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->matrixProto, "countIf", {"f"}, countIfFn), 4);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->stringProto, "countIf", {"f"}, countIfFn), 4);
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->setProto, "countIf", {"f"}, countIfFn), 4);

    // ★ 三向比较器：返回实数，取符号；bool/其他类型直接报错，避免误用 >= 谓词。
    auto cmpLess = [](const Value& f, const Value& a, const Value& b) -> bool {
        Value r = safeCallValue(f, { a, b });
        return VM::activeVM->compareResultSign(r, "sort() comparator") < 0;
    };

    // ★ sort / sorted 的分工：sort 只作用于可变容器（list），原地排序并返回自身；
    //   sorted 一律返回副本（string → 新字符串，list → 新 list，matrix → 行数组）。
    auto sortedCore = [this, cmpLess](const Value& argList, const Value& cmp) -> Value {
        Value arg = argList;
        // ★ 字符串：排序后仍返回字符串（与 reverse 一致）。
        //   摊成字符 list（GcObjGuard 护住全部元素）复用既有 list 排序，再拼回字符串。
        if (arg.isString()) {
            ObjList* chars = GcHeap::get().allocate<ObjList>();
            GcObjGuard charsGuard(chars);
            ObjString* objStr = arg.asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char ch : str) chars->vec.push_back(Value(std::string(1, ch)));
            } else {
                size_t len = objStr->charLength;
                for (size_t i = 0; i < len; ++i) chars->vec.push_back(Value(utf8::substring(str, i, 1, false)));
            }
            if (!cmp.isNone()) {
                if (!callableAcceptsArgCount(cmp, 2)) JC2_THROW(RuntimeError, "sorted() comparator must be a 2-parameter function.");
                std::stable_sort(chars->vec.begin(), chars->vec.end(), [&](const Value& a, const Value& b) {
                    return cmpLess(cmp, a, b);
                });
            } else {
                std::stable_sort(chars->vec.begin(), chars->vec.end(), [this](const Value& a, const Value& b) {
                    return VM::activeVM->compareValues(a, b) < 0;
                });
            }
            std::string out;
            for (const auto& v : chars->vec) out += v.asString();
            return Value(out);
        }

        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        if (arg.isObjType(ObjType::LIST)) {
            L->vec = static_cast<ObjList*>(arg.asObj())->vec;
        } else if (arg.isObjType(ObjType::REAL_MATRIX)) {
            const auto& m = static_cast<ObjRealMatrix*>(arg.asObj())->mat;
            for (int r = 0; r < m.getRows(); ++r)
                for (int c = 0; c < m.getCols(); ++c) L->vec.push_back(Value(m(r, c)));
        } else if (arg.isObjType(ObjType::COMPLEX_MATRIX)) {
            const auto& m = static_cast<ObjComplexMatrix*>(arg.asObj())->mat;
            for (int r = 0; r < m.getRows(); ++r)
                for (int c = 0; c < m.getCols(); ++c) L->vec.push_back(Value(m(r, c)));
        } else {
            JC2_THROW(TypeError, "sorted() expects a list, string or matrix.");
        }

        if (!cmp.isNone()) {
            if (!callableAcceptsArgCount(cmp, 2)) JC2_THROW(RuntimeError, "sorted() comparator must be a 2-parameter function.");
            std::stable_sort(L->vec.begin(), L->vec.end(), [&](const Value& a, const Value& b) {
                return cmpLess(cmp, a, b);
            });
        } else {
            std::stable_sort(L->vec.begin(), L->vec.end(), [this](const Value& a, const Value& b) {
                return VM::activeVM->compareValues(a, b) < 0;
            });
        }
        return Value(L);
    };

    auto sortedFn = [sortedCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return sortedCore(self, !args[0].isUninit() ? args[0] : Value::none());
    };
    VM::activeVM->registerOrderOperation(regMethod(VM::activeVM->listProto, "sorted", {"cmp"}, sortedFn, 1), 3);
    VM::activeVM->registerOrderOperation(regMethod(VM::activeVM->stringProto, "sorted", {"cmp"}, sortedFn, 1), 3);
    VM::activeVM->registerOrderOperation(regMethod(VM::activeVM->matrixProto, "sorted", {"cmp"}, sortedFn, 1), 3);

    // ★ sort：仅 list 可变。原地排序，返回同一个 list（与 push/insert/merge 一致）。
    auto sortInPlaceFn = [this, cmpLess](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (!self.isObjType(ObjType::LIST)) JC2_THROW(TypeError, "sort() is only available on lists; use sorted() for a copy.");
        ObjList* L = static_cast<ObjList*>(self.asObj());
        L->checkModify();
        Value cmp = !args[0].isUninit() ? args[0] : Value::none();
        if (!cmp.isNone()) {
            if (!callableAcceptsArgCount(cmp, 2)) JC2_THROW(RuntimeError, "sort() comparator must be a 2-parameter function.");
            std::stable_sort(L->vec.begin(), L->vec.end(), [&](const Value& a, const Value& b) {
                return cmpLess(cmp, a, b);
            });
        } else {
            std::stable_sort(L->vec.begin(), L->vec.end(), [this](const Value& a, const Value& b) {
                return VM::activeVM->compareValues(a, b) < 0;
            });
        }
        return self;
    };
    VM::activeVM->registerOrderOperation(regMethod(VM::activeVM->listProto, "sort", {"cmp"}, sortInPlaceFn, 1), 0);

    // ==== dict 高阶函数（pair 优先：map/filter/reduce/any/all/countIf 回调收 @[k,v] frozen list）====
    auto makeDictPair = [](const Value& k, const Value& v) -> Value {
        ObjList* pair = GcHeap::get().allocate<ObjList>();
        pair->vec.push_back(k);
        pair->vec.push_back(v);
        pair->is_frozen = true;
        return Value(pair);
    };

    auto dictMapCore = [this, makeDictPair](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "map() requires a single-parameter function.");
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        ObjDict* result = GcHeap::get().allocate<ObjDict>();
        GcObjGuard resultGuard(result);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            Value pairVal = makeDictPair(k, v);
            GcValueGuard pairGuard(pairVal);
            Value newPair = safeCallValue(f, { pairVal });
            GcValueGuard newPairGuard(newPair);
            if (!newPair.isObjType(ObjType::LIST) || static_cast<ObjList*>(newPair.asObj())->vec.size() != 2) {
                JC2_THROW(TypeError, "map() callback must return a @[key, value] pair.");
            }
            const auto& np = static_cast<ObjList*>(newPair.asObj())->vec;
            result->set(np[0], np[1]);
        }
        return Value(result);
    };
    auto dictMapFn = [dictMapCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return dictMapCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "map", {"f"}, dictMapFn), 0);

    auto dictMapValuesCore = [this](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "mapValues() requires a single-parameter function.");
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        ObjDict* result = GcHeap::get().allocate<ObjDict>();
        GcObjGuard resultGuard(result);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            result->set(k, safeCallValue(f, { v }));
        }
        return Value(result);
    };
    auto dictMapValuesFn = [dictMapValuesCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return dictMapValuesCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "mapValues", {"f"}, dictMapValuesFn), 6);

    auto dictMapKeysCore = [this](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "mapKeys() requires a single-parameter function.");
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        ObjDict* result = GcHeap::get().allocate<ObjDict>();
        GcObjGuard resultGuard(result);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            result->set(safeCallValue(f, { k }), v);
        }
        return Value(result);
    };
    auto dictMapKeysFn = [dictMapKeysCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return dictMapKeysCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "mapKeys", {"f"}, dictMapKeysFn), 7);

    auto dictFilterCore = [this, makeDictPair](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "filter() requires a single-parameter function.");
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        ObjDict* result = GcHeap::get().allocate<ObjDict>();
        GcObjGuard resultGuard(result);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            Value pairVal = makeDictPair(k, v);
            GcValueGuard pairGuard(pairVal);
            if (safeCallValue(f, { pairVal }).truthy()) result->set(k, v);
        }
        return Value(result);
    };
    auto dictFilterFn = [dictFilterCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return dictFilterCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "filter", {"f"}, dictFilterFn), 1);

    auto dictReduceCore = [this, makeDictPair](const Value& argList, const Value& f, const Value& initVal) -> Value {
        if (!callableAcceptsArgCount(f, 2)) JC2_THROW(RuntimeError, "reduce() requires a two-parameter function.");
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        Value acc;
        bool first = true;
        if (!initVal.isNone()) { acc = initVal; first = false; }
        GcValueGuard guard(acc);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            Value pairVal = makeDictPair(k, v);
            GcValueGuard pairGuard(pairVal);
            if (first) { acc = pairVal; first = false; }
            else acc = safeCallValue(f, { acc, pairVal });
        }
        if (first) JC2_THROW(RuntimeError, "reduce() on empty.");
        return acc;
    };
    auto dictReduceFn = [dictReduceCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value initVal = !args[1].isUninit() ? args[1] : Value::none();
        return dictReduceCore(self, args[0], initVal);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "reduce", {"f", "init"}, dictReduceFn, 1), 5);

    auto dictAnyAllCore = [this, makeDictPair](const Value& argList, const Value& f, auto checkFn) -> Value {
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        bool found = false;
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            Value pairVal = makeDictPair(k, v);
            GcValueGuard pairGuard(pairVal);
            if (checkFn(safeCallValue(f, { pairVal }).truthy())) { found = true; break; }
        }
        return Value(found);
    };

    auto dictAnyFn = [dictAnyAllCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return dictAnyAllCore(self, args[0], [](bool res) { return res; });
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "any", {"f"}, dictAnyFn), 2);

    auto dictAllFn = [dictAnyAllCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value res = dictAnyAllCore(self, args[0], [](bool res) { return !res; });
        return Value(!res.asBool());
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "all", {"f"}, dictAllFn), 3);

    auto dictCountIfCore = [this, makeDictPair](const Value& argList, const Value& f) -> Value {
        if (!callableAcceptsArgCount(f, 1)) JC2_THROW(RuntimeError, "countIf() requires a single-parameter function.");
        ObjDict* d = static_cast<ObjDict*>(argList.asObj());
        int c = 0;
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            jc::checkInterrupt();
            Value pairVal = makeDictPair(k, v);
            GcValueGuard pairGuard(pairVal);
            if (safeCallValue(f, { pairVal }).truthy()) c++;
        }
        return Value::fromInt32(c);
    };
    auto dictCountIfFn = [dictCountIfCore](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        return dictCountIfCore(self, args[0]);
    };
    VM::activeVM->registerCallbackOperation(regMethod(VM::activeVM->dictProto, "countIf", {"f"}, dictCountIfFn), 4);

}

// =================================================================
// [Phase 2] 微积分引擎
// =================================================================

}  // namespace jc
