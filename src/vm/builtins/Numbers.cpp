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

void BuiltinRegistry::registerNumberTheory() {
    auto toBigInt = [](const Value& v) -> BigInt {
        if (v.isInt32()) return BigInt(v.asInt32());
        if (v.isBigInt()) return static_cast<ObjBigInt*>(v.asObj())->num;
        return BigInt(static_cast<int64_t>(std::round(v.asFloat())));
    };

    auto toInt64 = [](const Value& v) -> int64_t {
        if (v.isInt32()) return v.asInt32();
        if (v.isBigInt()) return static_cast<ObjBigInt*>(v.asObj())->num.toInt64();
        return static_cast<int64_t>(std::round(v.asFloat()));
    };

    regModule(math_ns, "factorial", { 1 }, [toInt64](const std::vector<Value>& args) -> Value { return Value(BigInt::factorial(toInt64(args[0]))); }, {"n"});
    regModule(math_ns, "fib", { 1 }, [toInt64](const std::vector<Value>& args) -> Value { return Value(BigInt::fibonacci(toInt64(args[0]))); }, {"n"});
    regModule(math_ns, "gcd", { 2 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt::gcd(toBigInt(args[0]), toBigInt(args[1]))); }, {"a", "b"});
    regModule(math_ns, "lcm", { 2 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt::lcm(toBigInt(args[0]), toBigInt(args[1]))); }, {"a", "b"});
    regModule(math_ns, "digits", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isInt32()) return Value::fromInt32(args[0].asInt32() == 0 ? 0 : static_cast<int32_t>(std::to_string(args[0].asInt32()).size() - (args[0].asInt32() < 0 ? 1 : 0)));
        if (args[0].isBigInt()) return Value::fromInt32(static_cast<int32_t>(static_cast<ObjBigInt*>(args[0].asObj())->num.digitCount()));
        JC2_THROW(TypeError, "expects an integer.");
    }, {"n"});
    regModule(math_ns, "isprime", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(toBigInt(args[0]).isPrime()); }, {"n"});
    regModule(math_ns, "nextPrime", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(toBigInt(args[0]).nextPrime()); }, {"n"});
    regModule(math_ns, "nthPrime", { 1 }, [toInt64](const std::vector<Value>& args) -> Value { return Value(BigInt::nthPrime(toInt64(args[0]))); }, {"k"});
    regModule(math_ns, "primePi", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt(toBigInt(args[0]).primePi())); }, {"n"});
    regModule(math_ns, "phi", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(toBigInt(args[0]).eulerPhi()); }, {"n"});
    regModule(math_ns, "divisors", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(toBigInt(args[0]).divisorCount()); }, {"n"});
    regModuleDefault(math_ns, "sigma", {"n", "k"}, 1, [toBigInt, toInt64](const std::vector<Value>& args) -> Value { int64_t k = args[1].isUninit() ? 1 : toInt64(args[1]); return Value(toBigInt(args[0]).divisorSum(k)); });
    regModule(math_ns, "omega", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt(toBigInt(args[0]).omega())); }, {"n"});
    regModule(math_ns, "bigOmega", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt(toBigInt(args[0]).bigOmega())); }, {"n"});
    regModule(math_ns, "mobius", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt(toBigInt(args[0]).mobius())); }, {"n"});
    regModule(math_ns, "isperfect", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(toBigInt(args[0]).isPerfect()); }, {"n"});
    regModule(math_ns, "mod", { 2 }, [toBigInt](const std::vector<Value>& args) -> Value {
        if ((args[0].isBigInt() || args[0].isInt32()) && (args[1].isBigInt() || args[1].isInt32())) return Value(BigInt::mathMod(toBigInt(args[0]), toBigInt(args[1])));
        if (args[0].isObjType(ObjType::FRACTION)) { const auto& f = static_cast<ObjFraction*>(args[0].asObj())->frac; if (f.getDen() == BigInt(1)) return Value(BigInt::mathMod(f.getNum(), toBigInt(args[1]))); }
        double a = args[0].asFloat(), b = args[1].asFloat();
        if (b == 0.0) JC2_THROW(MathError, "Modulo by zero.");
        double r = std::fmod(a, b); if (r < 0) r += std::abs(b); return Value(r);
    }, {"a", "b"});
    regModule(math_ns, "modpow", { 3 }, [toBigInt](const std::vector<Value>& args) -> Value { return Value(BigInt::modPow(toBigInt(args[0]), toBigInt(args[1]), toBigInt(args[2]))); }, {"a", "e", "m"});
    regModule(math_ns, "C", { 2 }, [toInt64](const std::vector<Value>& args) -> Value { int64_t n = toInt64(args[0]), k = toInt64(args[1]); if (n<0||k<0) JC2_THROW(MathError, "C(n,k) requires non-negative integers."); if (k>n) return Value(BigInt(0)); if (k>n-k) k = n-k; BigInt result(1); for (int64_t i = 0; i < k; ++i) { jc::checkInterrupt(); result = result*BigInt(n-i); result = result/BigInt(i+1); } return Value(result); }, {"n", "k"});
    regModule(math_ns, "A", { 2 }, [toInt64](const std::vector<Value>& args) -> Value { int64_t n = toInt64(args[0]), k = toInt64(args[1]); if (n<0||k<0) JC2_THROW(MathError, "A(n,k) requires non-negative integers."); if (k>n) return Value(BigInt(0)); BigInt result(1); for (int64_t i = 0; i < k; ++i) { jc::checkInterrupt(); result = result*BigInt(n-i); } return Value(result); }, {"n", "k"});
    regModule(math_ns, "catalan", { 1 }, [toInt64](const std::vector<Value>& args) -> Value { int64_t n = toInt64(args[0]); if (n<0) JC2_THROW(MathError, "catalan(n) requires non-negative integer."); BigInt result(1); for (int64_t i = 0; i < n; ++i) { jc::checkInterrupt(); result = result*BigInt(2*n-i); result = result/BigInt(i+1); } result = result/BigInt(n+1); return Value(result); }, {"n"});

    regModule(math_ns, "factor", { 1 }, [toBigInt](const std::vector<Value>& args) -> Value {
        auto factors = toBigInt(args[0]).factorize();
        ObjDict* d = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(d);
        for (const auto& f : factors) {
            Value k(f.first);
            Value v = Value::fromInt32(f.second);
            d->set(k, v);
        }
        return Value(d);
    }, {"n"});
}

// =================================================================
// [12] 统计（用静态 helper，无需 this）
// =================================================================
void BuiltinRegistry::registerStatistics() {
    auto meanFn = [](const std::vector<Value>&) -> Value { auto d = extractDS(helpers::nativeSelfStack.back(), "mean"); return Value(computeMean(d)); };
    regMethod(VM::activeVM->listProto, "mean", {}, meanFn);
    regMethod(VM::activeVM->matrixProto, "mean", {}, meanFn);

    auto varFn = [](const std::vector<Value>&) -> Value { auto d = extractDS(helpers::nativeSelfStack.back(), "var"); return Value(computeVar(d)); };
    regMethod(VM::activeVM->listProto, "var", {}, varFn);
    regMethod(VM::activeVM->matrixProto, "var", {}, varFn);

    auto svarFn = [](const std::vector<Value>&) -> Value { auto d = extractDS(helpers::nativeSelfStack.back(), "svar"); if (d.size()<2) JC2_THROW(MathError, "Sample variance requires at least 2 data points."); return Value(computeSvar(d)); };
    regMethod(VM::activeVM->listProto, "svar", {}, svarFn);
    regMethod(VM::activeVM->matrixProto, "svar", {}, svarFn);

    auto stdFn = [](const std::vector<Value>&) -> Value { auto d = extractDS(helpers::nativeSelfStack.back(), "std"); return Value(computeStd(d)); };
    regMethod(VM::activeVM->listProto, "std", {}, stdFn);
    regMethod(VM::activeVM->matrixProto, "std", {}, stdFn);

    auto sstdFn = [](const std::vector<Value>&) -> Value { auto d = extractDS(helpers::nativeSelfStack.back(), "sstd"); if (d.size()<2) JC2_THROW(MathError, "Sample std requires at least 2 data points."); return Value(std::sqrt(computeSvar(d))); };
    regMethod(VM::activeVM->listProto, "sstd", {}, sstdFn);
    regMethod(VM::activeVM->matrixProto, "sstd", {}, sstdFn);

    auto maxFn = [this](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value mx;
        GcValueGuard mxGuard(mx);
        bool first = true;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            if (first) { mx = nextVal; first = false; }
            else if (VM::activeVM->compareValues(nextVal, mx) > 0) mx = nextVal;
            return true;
        })) {
            if (first) JC2_THROW(MathError, "Cannot compute max of empty iterable.");
            return mx;
        }
        if (self.isObjType(ObjType::LIST)) {
            const auto& L = static_cast<ObjList*>(self.asObj())->vec;
            if (L.empty()) JC2_THROW(MathError, "Cannot compute max of empty list.");
            Value listMx = L[0];
            GcValueGuard listMxGuard(listMx);
            for (size_t i = 1; i < L.size(); ++i) {
                Value v = L[i];
                if (VM::activeVM->compareValues(v, listMx) > 0) listMx = v;
            }
            return listMx;
        }
        if (self.isObjType(ObjType::SET)) {
            ObjSet* S = static_cast<ObjSet*>(self.asObj());
            if (S->liveSize() == 0) JC2_THROW(MathError, "Cannot compute max of empty set.");
            Value setMx = Value::none();
            GcValueGuard setMxGuard(setMx);
            bool firstLive = true;
            for (size_t i = 0; i < S->storageSize(); ++i) {
                if (!S->isAlive(i)) continue;
                Value v = S->keyAt(i);
                if (firstLive) { setMx = v; firstLive = false; }
                else if (VM::activeVM->compareValues(v, setMx) > 0) setMx = v;
            }
            return setMx;
        }
        auto d = extractDS(self, "max");
        double mx_d = d[0]; for (double v : d) if (v > mx_d) mx_d = v; return Value(mx_d);
    };
    VM::activeVM->registerOrderOperation(regMethod(VM::activeVM->listProto, "max", {}, maxFn), 2);
    regMethod(VM::activeVM->matrixProto, "max", {}, maxFn);
    regMethod(VM::activeVM->setProto, "max", {}, maxFn);

    auto minFn = [this](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value mn;
        GcValueGuard mnGuard(mn);
        bool first = true;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            if (first) { mn = nextVal; first = false; }
            else if (VM::activeVM->compareValues(nextVal, mn) < 0) mn = nextVal;
            return true;
        })) {
            if (first) JC2_THROW(MathError, "Cannot compute min of empty iterable.");
            return mn;
        }
        if (self.isObjType(ObjType::LIST)) {
            const auto& L = static_cast<ObjList*>(self.asObj())->vec;
            if (L.empty()) JC2_THROW(MathError, "Cannot compute min of empty list.");
            Value listMn = L[0];
            GcValueGuard listMnGuard(listMn);
            for (size_t i = 1; i < L.size(); ++i) {
                Value v = L[i];
                if (VM::activeVM->compareValues(v, listMn) < 0) listMn = v;
            }
            return listMn;
        }
        if (self.isObjType(ObjType::SET)) {
            ObjSet* S = static_cast<ObjSet*>(self.asObj());
            if (S->liveSize() == 0) JC2_THROW(MathError, "Cannot compute min of empty set.");
            Value setMn = Value::none();
            GcValueGuard setMnGuard(setMn);
            bool firstLive = true;
            for (size_t i = 0; i < S->storageSize(); ++i) {
                if (!S->isAlive(i)) continue;
                Value v = S->keyAt(i);
                if (firstLive) { setMn = v; firstLive = false; }
                else if (VM::activeVM->compareValues(v, setMn) < 0) setMn = v;
            }
            return setMn;
        }
        auto d = extractDS(self, "min");
        double mn_d = d[0]; for (double v : d) if (v < mn_d) mn_d = v; return Value(mn_d);
    };
    VM::activeVM->registerOrderOperation(regMethod(VM::activeVM->listProto, "min", {}, minFn), 1);
    regMethod(VM::activeVM->matrixProto, "min", {}, minFn);
    regMethod(VM::activeVM->setProto, "min", {}, minFn);

    auto spanFn = [this](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value mn, mx;
        GcValueGuard mnGuard(mn);
        GcValueGuard mxGuard(mx);
        bool first = true;
        if (helpers::iterateIterable(self, [&](const Value& nextVal) {
            if (first) { mn = nextVal; mx = nextVal; first = false; }
            else {
                if (VM::activeVM->compareValues(nextVal, mx) > 0) mx = nextVal;
                if (VM::activeVM->compareValues(nextVal, mn) < 0) mn = nextVal;
            }
            return true;
        })) {
            if (first) JC2_THROW(MathError, "Cannot compute span of empty iterable.");
            return mx - mn;
        }
        if (self.isObjType(ObjType::LIST)) {
            const auto& L = static_cast<ObjList*>(self.asObj())->vec;
            if (L.empty()) JC2_THROW(MathError, "Cannot compute span of empty list.");
            Value listMn = L[0];
            Value listMx = L[0];
            GcValueGuard listMnGuard(listMn);
            GcValueGuard listMxGuard(listMx);
            for (size_t i = 1; i < L.size(); ++i) {
                Value v = L[i];
                if (VM::activeVM->compareValues(v, listMx) > 0) listMx = v;
                if (VM::activeVM->compareValues(v, listMn) < 0) listMn = v;
            }
            return listMx - listMn;
        }
        if (self.isObjType(ObjType::SET)) {
            ObjSet* S = static_cast<ObjSet*>(self.asObj());
            if (S->liveSize() == 0) JC2_THROW(MathError, "Cannot compute span of empty set.");
            Value setMn = Value::none();
            Value setMx = Value::none();
            GcValueGuard setSpanMnGuard(setMn);
            GcValueGuard setSpanMxGuard(setMx);
            bool firstLive = true;
            for (size_t i = 0; i < S->storageSize(); ++i) {
                if (!S->isAlive(i)) continue;
                Value v = S->keyAt(i);
                if (firstLive) { setMn = v; setMx = v; firstLive = false; continue; }
                if (VM::activeVM->compareValues(v, setMx) > 0) setMx = v;
                if (VM::activeVM->compareValues(v, setMn) < 0) setMn = v;
            }
            return setMx - setMn;
        }
        auto d = extractDS(self, "span");
        double mx_d = d[0], mn_d = d[0];
        for (double v : d) { if (v > mx_d) mx_d = v; if (v < mn_d) mn_d = v; }
        return Value(mx_d - mn_d);
    };
    regMethod(VM::activeVM->listProto, "span", {}, spanFn);
    regMethod(VM::activeVM->matrixProto, "span", {}, spanFn);
    regMethod(VM::activeVM->setProto, "span", {}, spanFn);

    auto percFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto d = extractDS(self, "perc");
        if (d.empty()) JC2_THROW(MathError, "Cannot compute percentile of empty dataset.");
        double p = args[0].asFloat();
        if (p<0||p>100) JC2_THROW(MathError, "Percentile must be [0,100].");
        std::sort(d.begin(), d.end());
        int n = static_cast<int>(d.size());
        double pos = (p/100.0) * n;
        int kk = static_cast<int>(std::ceil(pos));
        if (kk <= 0) return Value(d[0]);
        if (kk >= n) return Value(d[n-1]);
        int m = kk - 1;
        double f = pos - kk;
        if (std::abs(f) > 1e-9) return Value(d[m]);
        if (kk < n) return Value((d[m] + d[kk]) / 2.0);
        return Value(d[m]);
    };
    regMethod(VM::activeVM->listProto, "perc", {"p"}, percFn);
    regMethod(VM::activeVM->matrixProto, "perc", {"p"}, percFn);

    auto medianFn = [percFn](const std::vector<Value>&) -> Value {
        return percFn({ Value(50.0) });
    };
    regMethod(VM::activeVM->listProto, "median", {}, medianFn);
    regMethod(VM::activeVM->matrixProto, "median", {}, medianFn);

    auto modeFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto d = extractDS(self, "mode");
        if (d.empty()) JC2_THROW(MathError, "Cannot compute mode of empty dataset.");
        struct Bucket { double representative; int count; };
        std::vector<Bucket> buckets;
        for (double v : d) { bool found = false; for (auto& bkt : buckets) { if (v == bkt.representative) { bkt.count++; found = true; break; } } if (!found) buckets.push_back({ v, 1 }); }
        int mx = 0; for (const auto& bkt : buckets) if (bkt.count > mx) mx = bkt.count;
        std::vector<double> modes; for (const auto& bkt : buckets) if (bkt.count == mx) modes.push_back(bkt.representative);
        std::sort(modes.begin(), modes.end());
        if (modes.size() == 1) return Value(modes[0]);
        return Value(RealMatrix(1, static_cast<int>(modes.size()), modes));
    };
    regMethod(VM::activeVM->listProto, "mode", {}, modeFn);
    regMethod(VM::activeVM->matrixProto, "mode", {}, modeFn);

    auto covFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto X = extractDS(self, "cov"), Y = extractDS(args[0], "cov");
        if (X.size()!=Y.size()) JC2_THROW(MathError, "Size mismatch.");
        return Value(computeCov(X, Y));
    };
    regMethod(VM::activeVM->listProto, "cov", {"Y"}, covFn);
    regMethod(VM::activeVM->matrixProto, "cov", {"Y"}, covFn);

    auto corrFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto X = extractDS(self, "corr"), Y = extractDS(args[0], "corr");
        if (X.size()!=Y.size()) JC2_THROW(MathError, "Size mismatch.");
        return Value(computeCorr(X, Y));
    };
    regMethod(VM::activeVM->listProto, "corr", {"Y"}, corrFn);
    regMethod(VM::activeVM->matrixProto, "corr", {"Y"}, corrFn);

    auto rsqFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto X = extractDS(self, "rsq"), Y = extractDS(args[0], "rsq");
        if (X.size()!=Y.size()) JC2_THROW(MathError, "Size mismatch.");
        double r = computeCorr(X, Y); return Value(r * r);
    };
    regMethod(VM::activeVM->listProto, "rsq", {"Y"}, rsqFn);
    regMethod(VM::activeVM->matrixProto, "rsq", {"Y"}, rsqFn);

    auto regressFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto X = extractDS(self, "regress"), Y = extractDS(args[0], "regress");
        if (X.size()!=Y.size()) JC2_THROW(MathError, "Size mismatch.");
        double vX = computeVar(X);
        if (vX == 0.0) JC2_THROW(MathError, "Zero variance in X.");
        double c = computeCov(X, Y);
        double b = c / vX, a = computeMean(Y) - b * computeMean(X);
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        L->vec.push_back(Value(a)); L->vec.push_back(Value(b));
        L->is_frozen = true; return Value(L);
    };
    regMethod(VM::activeVM->listProto, "regress", {"Y"}, regressFn);
    regMethod(VM::activeVM->matrixProto, "regress", {"Y"}, regressFn);
}

// =================================================================
// [13] 随机数
// =================================================================
void BuiltinRegistry::registerRandom() {
    regModuleDefault(random_ns, "rand", {"min", "max"}, 2, [](const std::vector<Value>& args) -> Value { static std::mt19937 gen(std::random_device{}()); if (args[0].isUninit() && args[1].isUninit()) return Value(std::uniform_real_distribution<double>(0,1)(gen)); if (args[0].isUninit() || args[1].isUninit()) JC2_THROW(TypeError, "rand() expects no arguments or both min and max."); double lo = args[0].asFloat(), hi = args[1].asFloat(); return Value(std::uniform_real_distribution<double>(lo, hi)(gen)); });
    regModule(random_ns, "randint", { 2 }, [](const std::vector<Value>& args) -> Value { static std::mt19937 gen(std::random_device{}()); return Value::fromInt32(std::uniform_int_distribution<int>(static_cast<int>(std::round(args[0].asFloat())), static_cast<int>(std::round(args[1].asFloat())))(gen)); }, {"min", "max"});
    regModuleDefault(random_ns, "randc", {"min", "max"}, 2, [](const std::vector<Value>& args) -> Value { static std::mt19937 gen(std::random_device{}()); double lo=0,hi=1; if (!args[0].isUninit() && !args[1].isUninit()){lo=args[0].asFloat();hi=args[1].asFloat();} else if (!args[0].isUninit() || !args[1].isUninit()) JC2_THROW(TypeError, "randc() expects no arguments or both min and max."); std::uniform_real_distribution<double> dist(lo,hi); return Value(Complex(dist(gen),dist(gen))); });
    regModuleDefault(random_ns, "randmat", {"r", "c", "min", "max"}, 2, [](const std::vector<Value>& args) -> Value { static std::mt19937 gen(std::random_device{}()); int r=static_cast<int>(std::round(args[0].asFloat())), c=static_cast<int>(std::round(args[1].asFloat())); double lo=0,hi=1; if (!args[2].isUninit() && !args[3].isUninit()){lo=args[2].asFloat();hi=args[3].asFloat();} else if (!args[2].isUninit() || !args[3].isUninit()) JC2_THROW(TypeError, "randmat() expects (r, c) or (r, c, min, max)."); std::uniform_real_distribution<double> dist(lo,hi); std::vector<double> d(r*c); for (auto& v:d) v=dist(gen); return Value(RealMatrix(r,c,d)); });
    regModuleDefault(random_ns, "randimat", {"r", "c", "min", "max"}, 2, [](const std::vector<Value>& args) -> Value { static std::mt19937 gen(std::random_device{}()); int r=static_cast<int>(std::round(args[0].asFloat())), c=static_cast<int>(std::round(args[1].asFloat())), lo=0, hi=10; if (!args[2].isUninit() && !args[3].isUninit()){lo=static_cast<int>(std::round(args[2].asFloat()));hi=static_cast<int>(std::round(args[3].asFloat()));} else if (!args[2].isUninit() || !args[3].isUninit()) JC2_THROW(TypeError, "randimat() expects (r, c) or (r, c, min, max)."); std::uniform_int_distribution<int> dist(lo,hi); std::vector<double> d(r*c); for (auto& v:d) v=static_cast<double>(dist(gen)); return Value(RealMatrix(r,c,d)); });
    regModuleDefault(random_ns, "randcmat", {"r", "c", "min", "max"}, 2, [](const std::vector<Value>& args) -> Value { static std::mt19937 gen(std::random_device{}()); int r=static_cast<int>(std::round(args[0].asFloat())), c=static_cast<int>(std::round(args[1].asFloat())); double lo=0,hi=1; if (!args[2].isUninit() && !args[3].isUninit()){lo=args[2].asFloat();hi=args[3].asFloat();} else if (!args[2].isUninit() || !args[3].isUninit()) JC2_THROW(TypeError, "randcmat() expects (r, c) or (r, c, min, max)."); std::uniform_real_distribution<double> dist(lo,hi); std::vector<Complex> d(r*c); for (auto& v:d) v=Complex(dist(gen),dist(gen)); return Value(ComplexMatrix(r,c,d)); });
    regModule(random_ns, "magic", { 1 }, [](const std::vector<Value>& args) -> Value { return Value(RealMatrix::magic(static_cast<int>(std::round(args[0].asFloat())))); }, {"n"});
}

// =================================================================
// [14] 系统工具（无状态部分）
// =================================================================

}  // namespace jc
