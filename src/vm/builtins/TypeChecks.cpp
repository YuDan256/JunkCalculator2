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

void BuiltinRegistry::registerTypeChecks() {

    // ═══ 字符串谓词已移到 string 方法 ═══

    reg("isempty", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isString())
            return Value(args[0].asString().empty());
        if (args[0].isObjType(ObjType::LIST))
            return Value(static_cast<ObjList*>(args[0].asObj())->vec.empty());
        if (args[0].isObjType(ObjType::DICT))
            return Value(static_cast<ObjDict*>(args[0].asObj())->liveSize() == 0);
        if (args[0].isObjType(ObjType::REAL_MATRIX)) {
            const auto& m = static_cast<ObjRealMatrix*>(args[0].asObj())->mat;
            return Value(m.getRows() == 0 || m.getCols() == 0);
        }
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) {
            const auto& m = static_cast<ObjComplexMatrix*>(args[0].asObj())->mat;
            return Value(m.getRows() == 0 || m.getCols() == 0);
        }
        if (args[0].isObjType(ObjType::SYM_MATRIX)) {
            const auto& m = static_cast<ObjSymMatrix*>(args[0].asObj())->mat;
            return Value(m.getRows() == 0 || m.getCols() == 0);
        }
        if (args[0].isObjType(ObjType::SET))
            return Value(static_cast<ObjSet*>(args[0].asObj())->liveSize() == 0);
        return Value(false);
        }, {"x"});

    // ═══ 特殊谓词 ═══

    regModule(math_ns, "isnan", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isFloat())
            return Value(std::isnan(args[0].asFloatRaw()));
        return Value(false);
        }, {"x"});

    regModule(math_ns, "isinf", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isFloat())
            return Value(std::isinf(args[0].asFloatRaw()));
        return Value(false);
        }, {"x"});

    regModule(math_ns, "isfinite", { 1 }, [](const std::vector<Value>& args) -> Value {
        const Value& v = args[0];
        if (v.isFloat()) return Value(std::isfinite(v.asFloatRaw()));
        if (v.isInt32() || v.isBigInt() || v.isObjType(ObjType::FRACTION)) return Value(true);
        return Value(false);
        }, {"x"});

    regModule(math_ns, "iseven", { 1 }, [](const std::vector<Value>& args) -> Value {
        const Value& v = args[0];
        if (v.isInt32()) return Value((v.asInt32() & 1) == 0);
        if (v.isBigInt()) return Value((static_cast<ObjBigInt*>(v.asObj())->num % BigInt(2)).isZero());
        if (v.isFloat()) {
            double d = v.asFloatRaw();
            return Value(std::isfinite(d) && d == std::floor(d) && std::fmod(d, 2.0) == 0.0);
        }
        return Value(false);
        }, {"x"});

    regModule(math_ns, "isodd", { 1 }, [](const std::vector<Value>& args) -> Value {
        const Value& v = args[0];
        if (v.isInt32()) return Value((v.asInt32() & 1) != 0);
        if (v.isBigInt()) return Value(!(static_cast<ObjBigInt*>(v.asObj())->num % BigInt(2)).isZero());
        if (v.isFloat()) {
            double d = v.asFloatRaw();
            return Value(std::isfinite(d) && d == std::floor(d) && std::fmod(d, 2.0) != 0.0);
        }
        return Value(false);
        }, {"x"});

    regModule(math_ns, "ispositive", { 1 }, [](const std::vector<Value>& args) -> Value {
        const Value& v = args[0];
        if (v.isInt32()) return Value(v.asInt32() > 0);
        if (v.isFloat()) return Value(v.asFloatRaw() > 0.0);
        if (v.isBigInt()) return Value(!static_cast<ObjBigInt*>(v.asObj())->num.isZero() && !static_cast<ObjBigInt*>(v.asObj())->num.isNegative());
        if (v.isObjType(ObjType::FRACTION)) return Value(static_cast<ObjFraction*>(v.asObj())->frac.toFloat() > 0.0);
        return Value(false);
        }, {"x"});

    regModule(math_ns, "isnegative", { 1 }, [](const std::vector<Value>& args) -> Value {
        const Value& v = args[0];
        if (v.isInt32()) return Value(v.asInt32() < 0);
        if (v.isFloat()) return Value(v.asFloatRaw() < 0.0);
        if (v.isBigInt()) return Value(static_cast<ObjBigInt*>(v.asObj())->num.isNegative());
        if (v.isObjType(ObjType::FRACTION)) return Value(static_cast<ObjFraction*>(v.asObj())->frac.toFloat() < 0.0);
        return Value(false);
        }, {"x"});

    regModule(math_ns, "iszero", { 1 }, [](const std::vector<Value>& args) -> Value {
        const Value& v = args[0];
        if (v.isInt32()) return Value(v.asInt32() == 0);
        if (v.isFloat()) return Value(v.asFloatRaw() == 0.0);
        if (v.isBigInt()) return Value(static_cast<ObjBigInt*>(v.asObj())->num.isZero());
        if (v.isComplex()) {
            const auto& c = static_cast<ObjComplex*>(v.asObj())->comp;
            return Value(c.real == 0.0 && c.imag == 0.0);
        }
        if (v.isObjType(ObjType::FRACTION)) return Value(static_cast<ObjFraction*>(v.asObj())->frac.getNum().isZero());
        return Value(false);
        }, {"x"});

    regModule(math_ns, "isapprox", { 2, 3, 4 }, [](const std::vector<Value>& args) -> Value {
        double rtol = (args.size() >= 3 && !args[2].isUninit()) ? args[2].asFloat() : 1e-9;
        double atol = (args.size() == 4 && !args[3].isUninit()) ? args[3].asFloat() : 0.0;

        // ★ 矩阵路径：同形状逐元素套用与标量相同的容差规则；形状不同返回 false。
        //   取值一律走 (r,c) 访问器（矩阵本版为列主序，直接碰 flat 会踩转置坑）。
        const bool aMat = args[0].isObjType(ObjType::REAL_MATRIX) || args[0].isObjType(ObjType::COMPLEX_MATRIX);
        const bool bMat = args[1].isObjType(ObjType::REAL_MATRIX) || args[1].isObjType(ObjType::COMPLEX_MATRIX);
        if (aMat || bMat) {
            if (!aMat || !bMat) {
                JC2_THROW(TypeError, "isapprox() cannot compare a matrix with a non-matrix.");
            }
            const ComplexMatrix A = args[0].asComplexMatrix();
            const ComplexMatrix B = args[1].asComplexMatrix();
            if (A.getRows() != B.getRows() || A.getCols() != B.getCols()) return Value(false);
            for (int r = 0; r < A.getRows(); ++r) {
                for (int c = 0; c < A.getCols(); ++c) {
                    const Complex x = A(r, c);
                    const Complex y = B(r, c);
                    if (std::isnan(x.real) || std::isnan(x.imag) || std::isnan(y.real) || std::isnan(y.imag)) {
                        return Value(false);
                    }
                    if (x.real == y.real && x.imag == y.imag) continue;
                    if (std::isinf(x.real) || std::isinf(x.imag) || std::isinf(y.real) || std::isinf(y.imag)) {
                        return Value(false);
                    }
                    const double diff = (x - y).modulus();
                    const double tol = std::max(atol, rtol * std::max(x.modulus(), y.modulus()));
                    if (!(diff <= tol)) return Value(false);
                }
            }
            return Value(true);
        }

        bool isComp = false;
        if (args[0].isComplex() || args[1].isComplex()) isComp = true;

        if (isComp) {
            Complex a = args[0].asComplex();
            Complex b = args[1].asComplex();
            if (std::isnan(a.real) || std::isnan(a.imag) || std::isnan(b.real) || std::isnan(b.imag)) return Value(false);
            if (a.real == b.real && a.imag == b.imag) return Value(true);
            if (std::isinf(a.real) || std::isinf(a.imag) || std::isinf(b.real) || std::isinf(b.imag)) return Value(false);
            double diff = (a - b).modulus();
            double tol = std::max(atol, rtol * std::max(a.modulus(), b.modulus()));
            return Value(diff <= tol);
        } else {
            double a = args[0].asFloat();
            double b = args[1].asFloat();
            if (std::isnan(a) || std::isnan(b)) return Value(false);
            if (a == b) return Value(true);
            if (std::isinf(a) || std::isinf(b)) return Value(false);
            double diff = std::abs(a - b);
            double tol = std::max(atol, rtol * std::max(std::abs(a), std::abs(b)));
            return Value(diff <= tol);
        }
        }, {"a", "b", "rtol", "atol"});
}

// =================================================================
// [Set] 无序去重集合
// =================================================================

}  // namespace jc

