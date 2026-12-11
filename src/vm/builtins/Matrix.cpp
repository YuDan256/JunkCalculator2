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

void BuiltinRegistry::registerMatrixOps() {

    auto matrixDispatch1 = [](const Value& arg, auto func) -> Value {
        if (arg.isObjType(ObjType::REAL_MATRIX)) return Value(func(static_cast<ObjRealMatrix*>(arg.asObj())->mat));
        if (arg.isObjType(ObjType::COMPLEX_MATRIX)) return Value(func(static_cast<ObjComplexMatrix*>(arg.asObj())->mat));
        if (arg.isObjType(ObjType::SYM_MATRIX)) return Value(func(static_cast<ObjSymMatrix*>(arg.asObj())->mat));
        JC2_THROW(TypeError, "Expected a matrix.");
    };

    // --- 逐元素运算 (Element-wise) ---
    auto elementWiseOp = [](const Value& a, const Value& b, const std::string& opName, auto scalarOp) -> Value {
        bool aMat = a.isObjType(ObjType::REAL_MATRIX) || a.isObjType(ObjType::COMPLEX_MATRIX) || a.isObjType(ObjType::SYM_MATRIX);
        bool bMat = b.isObjType(ObjType::REAL_MATRIX) || b.isObjType(ObjType::COMPLEX_MATRIX) || b.isObjType(ObjType::SYM_MATRIX);

        if (!aMat && !bMat) return scalarOp(a, b);

        int r1 = 1, c1 = 1, r2 = 1, c2 = 1;
        auto getDims = [](const Value& v, int& r, int& c) {
            if (v.isObjType(ObjType::REAL_MATRIX)) { r = static_cast<ObjRealMatrix*>(v.asObj())->mat.getRows(); c = static_cast<ObjRealMatrix*>(v.asObj())->mat.getCols(); }
            else if (v.isObjType(ObjType::COMPLEX_MATRIX)) { r = static_cast<ObjComplexMatrix*>(v.asObj())->mat.getRows(); c = static_cast<ObjComplexMatrix*>(v.asObj())->mat.getCols(); }
            else if (v.isObjType(ObjType::SYM_MATRIX)) { r = static_cast<ObjSymMatrix*>(v.asObj())->mat.getRows(); c = static_cast<ObjSymMatrix*>(v.asObj())->mat.getCols(); }
        };
        getDims(a, r1, c1); getDims(b, r2, c2);

        if (aMat && bMat && (r1 != r2 || c1 != c2)) JC2_THROW(MathError, "Dimension mismatch in " + opName + "() (" + std::to_string(r1) + "x" + std::to_string(c1) + " vs " + std::to_string(r2) + "x" + std::to_string(c2) + ").");

        int r = std::max(r1, r2);
        int c = std::max(c1, c2);

        auto getElem = [](const Value& v, int idx) -> Value {
            if (v.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()[idx]);
            if (v.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData()[idx]);
            if (v.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(v.asObj())->mat.rawData()[idx]);
            return v;
        };

        Value firstRes = scalarOp(getElem(a, 0), getElem(b, 0));
        bool isComp = firstRes.isComplex();
        bool isSym = firstRes.isSymbolic();

        if (isSym) {
            std::vector<SymExpr> flatSym(r * c);
            for (int i = 0; i < r * c; ++i) {
                flatSym[i] = scalarOp(getElem(a, aMat ? i : 0), getElem(b, bMat ? i : 0)).asSymbolic();
            }
            return Value(SymMatrix(r, c, flatSym));
        } else if (isComp) {
            std::vector<Complex> flatComp(r * c);
            for (int i = 0; i < r * c; ++i) {
                flatComp[i] = scalarOp(getElem(a, aMat ? i : 0), getElem(b, bMat ? i : 0)).asComplex();
            }
            return Value(ComplexMatrix(r, c, flatComp));
        } else {
            std::vector<double> flatReal(r * c);
            for (int i = 0; i < r * c; ++i) {
                flatReal[i] = scalarOp(getElem(a, aMat ? i : 0), getElem(b, bMat ? i : 0)).asFloat();
            }
            return Value(RealMatrix(r, c, flatReal));
        }
    };

    regMethod(VM::activeVM->matrixProto, "addE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value {
        return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "addE", [](const Value& a, const Value& b) {
            return a + b;
        });
    });
    regMethod(VM::activeVM->matrixProto, "subE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "subE", [](const Value& a, const Value& b) { return a - b; }); });
    regMethod(VM::activeVM->matrixProto, "mulE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "mulE", [](const Value& a, const Value& b) { return a * b; }); });
    regMethod(VM::activeVM->matrixProto, "divE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "divE", [](const Value& a, const Value& b) { return a / b; }); });
    regMethod(VM::activeVM->matrixProto, "idivE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value {
        return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "idivE", [](const Value& a, const Value& b) {
            if (a.isBigInt() && b.isBigInt()) {
                BigInt ba = a.asBigInt(), bb = b.asBigInt();
                if (bb.isZero()) JC2_THROW(MathError, "Division by zero.");
                return Value(ba / bb);
            }
            double da = a.asFloat(), db = b.asFloat();
            if (db == 0.0) JC2_THROW(MathError, "Division by zero.");
            return Value(BigInt(static_cast<int64_t>(std::trunc(da / db))));
        });
    });
    regMethod(VM::activeVM->matrixProto, "powE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "powE", [](const Value& a, const Value& b) { return a ^ b; }); });
    regMethod(VM::activeVM->matrixProto, "modE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value {
        return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "modE", [](const Value& a, const Value& b) {
            if (a.isComplex() && !b.isComplex()) {
                Complex ca = a.asComplex();
                double cb = b.asFloat();
                if (cb == 0.0) JC2_THROW(MathError, "Modulo by zero.");
                double re = std::fmod(ca.real, cb);
                double im = std::fmod(ca.imag, cb);
                if (re < 0) re += std::abs(cb);
                if (im < 0) im += std::abs(cb);
                return Value(Complex(re, im));
            }
            return a % b;
        });
    });
    regMethod(VM::activeVM->matrixProto, "eqE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "eqE", [](const Value& a, const Value& b) { return Value::fromInt32(helpers::checkEqual(a, b) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "neqE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "neqE", [](const Value& a, const Value& b) { return Value::fromInt32(!helpers::checkEqual(a, b) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "ltE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "ltE", [](const Value& a, const Value& b) { return Value::fromInt32(helpers::checkLess(a, b) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "leE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "leE", [](const Value& a, const Value& b) { return Value::fromInt32(!helpers::checkGreater(a, b) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "gtE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "gtE", [](const Value& a, const Value& b) { return Value::fromInt32(helpers::checkGreater(a, b) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "geE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "geE", [](const Value& a, const Value& b) { return Value::fromInt32(!helpers::checkLess(a, b) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "maxE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "maxE", [](const Value& a, const Value& b) { return helpers::checkGreater(a, b) ? a : b; }); });
    regMethod(VM::activeVM->matrixProto, "minE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "minE", [](const Value& a, const Value& b) { return helpers::checkLess(a, b) ? a : b; }); });
    regMethod(VM::activeVM->matrixProto, "andE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "andE", [](const Value& a, const Value& b) { return Value::fromInt32((a.truthy() && b.truthy()) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "orE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "orE", [](const Value& a, const Value& b) { return Value::fromInt32((a.truthy() || b.truthy()) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "xorE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "xorE", [](const Value& a, const Value& b) { return Value::fromInt32((a.truthy() != b.truthy()) ? 1 : 0); }); });
    regMethod(VM::activeVM->matrixProto, "atan2E", {"X"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "atan2E", [](const Value& a, const Value& b) { return Value(std::atan2(a.asFloat(), b.asFloat())); }); });
    regMethod(VM::activeVM->matrixProto, "hypotE", {"B"}, [elementWiseOp](const std::vector<Value>& args) -> Value { return elementWiseOp(helpers::nativeSelfStack.back(), args[0], "hypotE", [](const Value& a, const Value& b) { return Value(std::hypot(a.asFloat(), b.asFloat())); }); });
    regMethod(VM::activeVM->matrixProto, "whereE", {"A", "B"}, [](const std::vector<Value>& args) -> Value {
        const Value& mask = helpers::nativeSelfStack.back(); const Value& a = args[0]; const Value& b = args[1];
        bool mMat = mask.isObjType(ObjType::REAL_MATRIX) || mask.isObjType(ObjType::COMPLEX_MATRIX) || mask.isObjType(ObjType::SYM_MATRIX);
        bool aMat = a.isObjType(ObjType::REAL_MATRIX) || a.isObjType(ObjType::COMPLEX_MATRIX) || a.isObjType(ObjType::SYM_MATRIX);
        bool bMat = b.isObjType(ObjType::REAL_MATRIX) || b.isObjType(ObjType::COMPLEX_MATRIX) || b.isObjType(ObjType::SYM_MATRIX);

        if (!mMat && !aMat && !bMat) return mask.truthy() ? a : b;

        int r = 1, c = 1;
        auto updateDims = [&](const Value& v) {
            if (v.isObjType(ObjType::REAL_MATRIX)) { r = std::max(r, static_cast<ObjRealMatrix*>(v.asObj())->mat.getRows()); c = std::max(c, static_cast<ObjRealMatrix*>(v.asObj())->mat.getCols()); }
            else if (v.isObjType(ObjType::COMPLEX_MATRIX)) { r = std::max(r, static_cast<ObjComplexMatrix*>(v.asObj())->mat.getRows()); c = std::max(c, static_cast<ObjComplexMatrix*>(v.asObj())->mat.getCols()); }
            else if (v.isObjType(ObjType::SYM_MATRIX)) { r = std::max(r, static_cast<ObjSymMatrix*>(v.asObj())->mat.getRows()); c = std::max(c, static_cast<ObjSymMatrix*>(v.asObj())->mat.getCols()); }
        };
        updateDims(mask); updateDims(a); updateDims(b);

        auto checkDims = [&](const Value& v, const std::string& name) {
            if (v.isObjType(ObjType::REAL_MATRIX)) { if (static_cast<ObjRealMatrix*>(v.asObj())->mat.getRows() != r || static_cast<ObjRealMatrix*>(v.asObj())->mat.getCols() != c) JC2_THROW(MathError, "Dimension mismatch in whereE() for " + name + " (expected " + std::to_string(r) + "x" + std::to_string(c) + ")."); }
            else if (v.isObjType(ObjType::COMPLEX_MATRIX)) { if (static_cast<ObjComplexMatrix*>(v.asObj())->mat.getRows() != r || static_cast<ObjComplexMatrix*>(v.asObj())->mat.getCols() != c) JC2_THROW(MathError, "Dimension mismatch in whereE() for " + name + " (expected " + std::to_string(r) + "x" + std::to_string(c) + ")."); }
            else if (v.isObjType(ObjType::SYM_MATRIX)) { if (static_cast<ObjSymMatrix*>(v.asObj())->mat.getRows() != r || static_cast<ObjSymMatrix*>(v.asObj())->mat.getCols() != c) JC2_THROW(MathError, "Dimension mismatch in whereE() for " + name + " (expected " + std::to_string(r) + "x" + std::to_string(c) + ")."); }
        };
        checkDims(mask, "mask"); checkDims(a, "true_val"); checkDims(b, "false_val");

        auto getElem = [&](const Value& v, int idx) -> Value {
            if (v.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData()[idx]);
            if (v.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData()[idx]);
            if (v.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(v.asObj())->mat.rawData()[idx]);
            return v;
        };

        bool isComp = false, isSym = false;
        if (a.isObjType(ObjType::SYM_MATRIX) || b.isObjType(ObjType::SYM_MATRIX)) isSym = true;
        else if (!aMat && a.isSymbolic()) isSym = true;
        else if (!bMat && b.isSymbolic()) isSym = true;
        else if (a.isObjType(ObjType::COMPLEX_MATRIX) || b.isObjType(ObjType::COMPLEX_MATRIX)) isComp = true;
        else if (!aMat && a.isComplex()) isComp = true;
        else if (!bMat && b.isComplex()) isComp = true;

        if (isSym) {
            std::vector<SymExpr> flatSym(r * c);
            for (int i = 0; i < r * c; ++i) {
                flatSym[i] = getElem(mask, mMat ? i : 0).truthy() ? getElem(a, aMat ? i : 0).asSymbolic() : getElem(b, bMat ? i : 0).asSymbolic();
            }
            return Value(SymMatrix(r, c, flatSym));
        } else if (isComp) {
            std::vector<Complex> flatComp(r * c);
            for (int i = 0; i < r * c; ++i) flatComp[i] = getElem(mask, mMat ? i : 0).truthy() ? getElem(a, aMat ? i : 0).asComplex() : getElem(b, bMat ? i : 0).asComplex();
            return Value(ComplexMatrix(r, c, flatComp));
        } else {
            std::vector<double> flatReal(r * c);
            for (int i = 0; i < r * c; ++i) flatReal[i] = getElem(mask, mMat ? i : 0).truthy() ? getElem(a, aMat ? i : 0).asFloat() : getElem(b, bMat ? i : 0).asFloat();
            return Value(RealMatrix(r, c, flatReal));
        }
    });

    // --- 性质 ---
    auto detFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.determinant());
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.determinant());
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.determinant());
        JC2_THROW(TypeError, "det() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "det", {}, detFn);

    auto invFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.inverse());
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.inverse());
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.inverse());
        JC2_THROW(TypeError, "inv() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "inv", {}, invFn);

    auto transFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.transpose());
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.transpose());
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.transpose());
        JC2_THROW(TypeError, "trans() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "trans", {}, transFn);

    auto gaussFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.gaussianElimination().first);
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.gaussianElimination().first);
        JC2_THROW(TypeError, "gauss() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "gauss", {}, gaussFn);

    auto matrixDispatchProto = [](const Value& arg, auto func) -> Value {
        if (arg.isObjType(ObjType::REAL_MATRIX)) return Value(func(static_cast<ObjRealMatrix*>(arg.asObj())->mat));
        if (arg.isObjType(ObjType::COMPLEX_MATRIX)) return Value(func(static_cast<ObjComplexMatrix*>(arg.asObj())->mat));
        if (arg.isObjType(ObjType::SYM_MATRIX)) return Value(func(static_cast<ObjSymMatrix*>(arg.asObj())->mat));
        JC2_THROW(TypeError, "Expected a matrix.");
    };

    auto rankFn = [matrixDispatchProto](const std::vector<Value>&) -> Value { return matrixDispatchProto(helpers::nativeSelfStack.back(), [](const auto& m) { return Value::fromInt32(m.rank()); }); };
    regMethod(VM::activeVM->matrixProto, "rank", {}, rankFn);

    auto trFn = [matrixDispatchProto](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.trace());
        return matrixDispatchProto(self, [](const auto& m) { return m.trace(); });
    };
    regMethod(VM::activeVM->matrixProto, "tr", {}, trFn);

    auto normFn = [matrixDispatchProto](const std::vector<Value>&) -> Value { return matrixDispatchProto(helpers::nativeSelfStack.back(), [](const auto& m) { return m.norm(); }); };
    regMethod(VM::activeVM->matrixProto, "norm", {}, normFn);

    auto condFn = [matrixDispatchProto](const std::vector<Value>&) -> Value { return matrixDispatchProto(helpers::nativeSelfStack.back(), [](const auto& m) { return m.condition(); }); };
    regMethod(VM::activeVM->matrixProto, "cond", {}, condFn);

    auto adjFn = [matrixDispatchProto](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.adjugate());
        return matrixDispatchProto(self, [](const auto& m) { return m.adjugate(); });
    };
    regMethod(VM::activeVM->matrixProto, "adj", {}, adjFn);

    auto permFn = [matrixDispatchProto](const std::vector<Value>&) -> Value { return matrixDispatchProto(helpers::nativeSelfStack.back(), [](const auto& m) { return m.permanent(); }); };
    regMethod(VM::activeVM->matrixProto, "perm", {}, permFn);

    auto sumFn = [matrixDispatch1, this](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value s(0.0);
        GcValueGuard sGuard(s);
        if (self.isObjType(ObjType::LIST)) {
            const auto& L = static_cast<ObjList*>(self.asObj())->vec;
            if (L.empty()) return Value::fromInt32(0);
            Value listSum = L[0];
            GcValueGuard listSumGuard(listSum);
            for (size_t i = 1; i < L.size(); ++i) {
                listSum = listSum + L[i];
            }
            return listSum;
        }
        if (self.isObjType(ObjType::SET)) {
            ObjSet* S = static_cast<ObjSet*>(self.asObj());
            if (S->liveSize() == 0) return Value::fromInt32(0);
            Value setSum = Value::none();
            GcValueGuard setSumGuard(setSum);
            bool firstLive = true;
            for (size_t i = 0; i < S->storageSize(); ++i) {
                if (!S->isAlive(i)) continue;
                if (firstLive) { setSum = S->keyAt(i); firstLive = false; }
                else setSum = setSum + S->keyAt(i);
            }
            return setSum;
        }
        return matrixDispatch1(self, [](const auto& m) { return m.sum(); });
    };
    regMethod(VM::activeVM->listProto, "sum", {}, sumFn);
    regMethod(VM::activeVM->matrixProto, "sum", {}, sumFn);
    regMethod(VM::activeVM->setProto, "sum", {}, sumFn);

    auto prodFn = [matrixDispatch1, this](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value p(1.0);
        GcValueGuard pGuard(p);
        if (self.isObjType(ObjType::LIST)) {
            const auto& L = static_cast<ObjList*>(self.asObj())->vec;
            if (L.empty()) return Value(1.0);
            Value listProd = L[0];
            GcValueGuard listProdGuard(listProd);
            for (size_t i = 1; i < L.size(); ++i) {
                listProd = listProd * L[i];
            }
            return listProd;
        }
        if (self.isObjType(ObjType::SET)) {
            ObjSet* S = static_cast<ObjSet*>(self.asObj());
            if (S->liveSize() == 0) return Value(1.0);
            Value setProd = Value::none();
            GcValueGuard setProdGuard(setProd);
            bool firstLive = true;
            for (size_t i = 0; i < S->storageSize(); ++i) {
                if (!S->isAlive(i)) continue;
                if (firstLive) { setProd = S->keyAt(i); firstLive = false; }
                else setProd = setProd * S->keyAt(i);
            }
            return setProd;
        }
        return matrixDispatch1(self, [](const auto& m) { return m.product(); });
    };
    regMethod(VM::activeVM->listProto, "prod", {}, prodFn);
    regMethod(VM::activeVM->matrixProto, "prod", {}, prodFn);
    regMethod(VM::activeVM->setProto, "prod", {}, prodFn);

    auto nullFn = [matrixDispatch1](const std::vector<Value>&) -> Value { return matrixDispatch1(helpers::nativeSelfStack.back(), [](const auto& m) { return m.nullSpace(); }); };
    regMethod(VM::activeVM->matrixProto, "null", {}, nullFn);

    auto orthFn = [matrixDispatch1](const std::vector<Value>&) -> Value { return matrixDispatch1(helpers::nativeSelfStack.back(), [](const auto& m) { return m.orthogonalize(); }); };
    regMethod(VM::activeVM->matrixProto, "orth", {}, orthFn);

    auto ctransFn = [matrixDispatch1](const std::vector<Value>&) -> Value { return matrixDispatch1(helpers::nativeSelfStack.back(), [](const auto& m) { return m.conjugateTranspose(); }); };
    regMethod(VM::activeVM->matrixProto, "ctrans", {}, ctransFn);

    auto mpowFn = [matrixDispatch1](const std::vector<Value>& args) -> Value {
        int n = static_cast<int>(std::round(args[0].asFloat()));
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.power(n));
        return matrixDispatch1(self, [n](const auto& m) { return m.power(n); });
    };
    regMethod(VM::activeVM->matrixProto, "mpow", {"n"}, mpowFn);

    // --- 维度 ---
    auto rowFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value::fromInt32(static_cast<ObjRealMatrix*>(self.asObj())->mat.getRows());
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value::fromInt32(static_cast<ObjComplexMatrix*>(self.asObj())->mat.getRows());
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value::fromInt32(static_cast<ObjSymMatrix*>(self.asObj())->mat.getRows());
        JC2_THROW(TypeError, "row() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "row", {}, rowFn);
    regMethod(VM::activeVM->matrixProto, "rows", {}, rowFn);

    auto colFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value::fromInt32(static_cast<ObjRealMatrix*>(self.asObj())->mat.getCols());
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value::fromInt32(static_cast<ObjComplexMatrix*>(self.asObj())->mat.getCols());
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value::fromInt32(static_cast<ObjSymMatrix*>(self.asObj())->mat.getCols());
        JC2_THROW(TypeError, "col() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "col", {}, colFn);
    regMethod(VM::activeVM->matrixProto, "cols", {}, colFn);

    auto prettyFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto readLimit = [](const Value& v, int fallback) -> int {
            if (v.isUninit()) return fallback;
            if (!v.isInt32() && !v.isFloat()) {
                JC2_THROW(TypeError, "pretty() limits must be integers.");
            }
            int n = static_cast<int>(v.asFloat());
            if (n < 0) JC2_THROW(ValueError, "pretty() limits must be >= 0.");
            return n;
        };
        PrintOptions options;
        options.twoDimensional = true;
        options.rows = readLimit(args[0], options.rows);
        options.cols = readLimit(args[1], options.cols);
        PrintBudget budget(options);
        std::ostringstream oss;
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            printMatrix(oss, static_cast<ObjRealMatrix*>(self.asObj())->mat, options, budget);
        } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            printMatrix(oss, static_cast<ObjComplexMatrix*>(self.asObj())->mat, options, budget);
        } else if (self.isObjType(ObjType::SYM_MATRIX)) {
            printSymMatrix(oss, static_cast<ObjSymMatrix*>(self.asObj())->mat, options, budget);
        } else {
            JC2_THROW(TypeError, "pretty() requires a matrix.");
        }
        return Value(oss.str());
    };
    regMethod(VM::activeVM->matrixProto, "pretty", {"rows", "cols"}, prettyFn, 2);

    // --- 元素/行列访问 ---
    auto getElementFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat(r, c));
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat(r, c));
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat(r, c));
        JC2_THROW(TypeError, "getElement() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "getElement", {"r", "c"}, getElementFn);

    // 显式降维：1x1 矩阵 → 标量
    auto itemFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
            if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "item() requires a 1x1 matrix.");
            return Value(m(0, 0));
        }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
            if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "item() requires a 1x1 matrix.");
            return Value(m(0, 0));
        }
        if (self.isObjType(ObjType::SYM_MATRIX)) {
            auto& m = static_cast<ObjSymMatrix*>(self.asObj())->mat;
            if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "item() requires a 1x1 matrix.");
            return Value(m(0, 0));
        }
        JC2_THROW(TypeError, "item() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "item", {}, itemFn);

    // 2D 切片读取（对应 setSlice）；切片返回视图（Matrix 零拷贝）
    auto getSliceFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value srVal = args[0], scVal = args[1];
        auto doSlice = [&](const auto& m) -> Value {
            int rows = m.getRows(), cols = m.getCols();
            auto parseIdx = [](const Value& v, int n, SliceInfo& si, bool& isSlice) -> int {
                if (v.isSlice()) {
                    si = static_cast<ObjSlice*>(v.asObj())->compute(n);
                    isSlice = true;
                    return 0;
                }
                int idx = static_cast<int>(std::round(v.asFloat()));
                if (idx < 0) idx += n;
                if (idx < 0 || idx >= n) JC2_THROW(RuntimeError, "getSlice() index " + std::to_string(idx) + " out of bounds (size " + std::to_string(n) + ").");
                isSlice = false;
                return idx;
            };
            SliceInfo srInfo, scInfo;
            bool srIsSlice = false, scIsSlice = false;
            int srScalar = parseIdx(srVal, rows, srInfo, srIsSlice);
            int scScalar = parseIdx(scVal, cols, scInfo, scIsSlice);
            if (!srIsSlice && !scIsSlice) {
                return Value(m(srScalar, scScalar));
            }
            int rStart = srIsSlice ? srInfo.start : srScalar;
            int rStep = srIsSlice ? srInfo.step : 1;
            int rCount = srIsSlice ? srInfo.count : 1;
            int cStart = scIsSlice ? scInfo.start : scScalar;
            int cStep = scIsSlice ? scInfo.step : 1;
            int cCount = scIsSlice ? scInfo.count : 1;
            return Value(m.view(rStart, rStep, rCount, cStart, cStep, cCount));
        };
        if (self.isObjType(ObjType::REAL_MATRIX)) return doSlice(static_cast<ObjRealMatrix*>(self.asObj())->mat);
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return doSlice(static_cast<ObjComplexMatrix*>(self.asObj())->mat);
        if (self.isObjType(ObjType::SYM_MATRIX)) return doSlice(static_cast<ObjSymMatrix*>(self.asObj())->mat);
        JC2_THROW(TypeError, "getSlice() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "getSlice", {"sr", "sc"}, getSliceFn);

    auto setElementFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix res = static_cast<ObjRealMatrix*>(self.asObj())->mat; res(r, c) = args[2].asFloat(); return Value(res); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix res = static_cast<ObjComplexMatrix*>(self.asObj())->mat; res(r, c) = args[2].asComplex(); return Value(res); }
        if (self.isObjType(ObjType::SYM_MATRIX)) { SymMatrix res = static_cast<ObjSymMatrix*>(self.asObj())->mat; res(r, c) = args[2].asSymbolic(); return Value(res); }
        JC2_THROW(TypeError, "setElement() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "setElement", {"r", "c", "val"}, setElementFn);

    auto setSliceFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        Value srVal = args[0], scVal = args[1], val = args[2];
        auto doSlice = [&](auto& m, auto toElem, auto asMat) {
            int rows = m.getRows(), cols = m.getCols();

            auto parseIdx = [](const Value& v, int n, SliceInfo& si, bool& isSlice) -> int {
                if (v.isSlice()) {
                    si = static_cast<ObjSlice*>(v.asObj())->compute(n);
                    isSlice = true;
                    return 0;
                }
                int idx = static_cast<int>(std::round(v.asFloat()));
                if (idx < 0) idx += n;
                if (idx < 0 || idx >= n) JC2_THROW(RuntimeError, "setSlice() index " + std::to_string(idx) + " out of bounds (size " + std::to_string(n) + ").");
                isSlice = false;
                return idx;
            };

            SliceInfo srInfo, scInfo;
            bool srIsSlice = false, scIsSlice = false;
            int srScalar = parseIdx(srVal, rows, srInfo, srIsSlice);
            int scScalar = parseIdx(scVal, cols, scInfo, scIsSlice);

            int dstR = srIsSlice ? srInfo.count : 1;
            int dstC = scIsSlice ? scInfo.count : 1;

            auto setAt = [&](int r, int c, auto v) {
                m(srIsSlice ? srInfo.start + r * srInfo.step : srScalar,
                  scIsSlice ? scInfo.start + c * scInfo.step : scScalar) = v;
            };

            if (val.isObjType(ObjType::REAL_MATRIX) || val.isObjType(ObjType::COMPLEX_MATRIX) || val.isObjType(ObjType::SYM_MATRIX)) {
                auto src = asMat(val);
                if (src.getRows() != dstR || src.getCols() != dstC)
                    JC2_THROW(RuntimeError, "setSlice() size mismatch.");
                for (int r = 0; r < dstR; ++r)
                    for (int c = 0; c < dstC; ++c)
                        setAt(r, c, src(r, c));
            } else if (val.isObjType(ObjType::LIST)) {
                const auto& vec = static_cast<ObjList*>(val.asObj())->vec;
                if (static_cast<int>(vec.size()) != dstR * dstC)
                    JC2_THROW(RuntimeError, "setSlice() size mismatch.");
                for (int r = 0; r < dstR; ++r)
                    for (int c = 0; c < dstC; ++c)
                        setAt(r, c, toElem(vec[r * dstC + c]));
            } else {
                auto sv = toElem(val);
                for (int r = 0; r < dstR; ++r)
                    for (int c = 0; c < dstC; ++c)
                        setAt(r, c, sv);
            }
        };
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
            doSlice(m, [](const Value& v) { return v.asFloat(); }, [](const Value& v) { return v.asRealMatrix(); });
            return Value(m);
        }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
            doSlice(m, [](const Value& v) { return v.asComplex(); }, [](const Value& v) { return v.asComplexMatrix(); });
            return Value(m);
        }
        if (self.isObjType(ObjType::SYM_MATRIX)) {
            SymMatrix m = static_cast<ObjSymMatrix*>(self.asObj())->mat;
            doSlice(m, [](const Value& v) { return v.asSymbolic(); }, [](const Value& v) { return v.asSymMatrix(); });
            return Value(m);
        }
        JC2_THROW(TypeError, "setSlice() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "setSlice", {"sr", "sc", "v"}, setSliceFn);

    // 行列操作（简写宏化）
    #define ROW_COL_OP_PROTO(NAME, BODY) \
    auto NAME##Fn = [](const std::vector<Value>& args) -> Value { \
        Value self = helpers::nativeSelfStack.back(); \
        int idx = static_cast<int>(std::round(args[0].asFloat())); \
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.BODY); \
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.BODY); \
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.BODY); \
        JC2_THROW(TypeError, "requires a matrix."); \
    }; \
    regMethod(VM::activeVM->matrixProto, #NAME, {"idx"}, NAME##Fn)

    ROW_COL_OP_PROTO(getR, getRow(idx));
    ROW_COL_OP_PROTO(getC, getCol(idx));
    ROW_COL_OP_PROTO(delR, deleteRow(idx));
    ROW_COL_OP_PROTO(delC, deleteCol(idx));
    #undef ROW_COL_OP_PROTO

    auto swapRFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r1 = static_cast<int>(std::round(args[0].asFloat())), r2 = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat; m.swapRows(r1, r2); return Value(m); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat; m.swapRows(r1, r2); return Value(m); }
        if (self.isObjType(ObjType::SYM_MATRIX)) { SymMatrix m = static_cast<ObjSymMatrix*>(self.asObj())->mat; m.swapRows(r1, r2); return Value(m); }
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "swapR", {"r1", "r2"}, swapRFn);

    auto swapCFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int c1 = static_cast<int>(std::round(args[0].asFloat())), c2 = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat; m.swapCols(c1, c2); return Value(m); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat; m.swapCols(c1, c2); return Value(m); }
        if (self.isObjType(ObjType::SYM_MATRIX)) { SymMatrix m = static_cast<ObjSymMatrix*>(self.asObj())->mat; m.swapCols(c1, c2); return Value(m); }
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "swapC", {"c1", "c2"}, swapCFn);

    auto multiRFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat; m.multiplyRow(r, args[1].asFloat()); return Value(m); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat; m.multiplyRow(r, args[1].asComplex()); return Value(m); }
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "multiR", {"r", "scalar"}, multiRFn);

    auto multiCFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int c = static_cast<int>(std::round(args[0].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat; double s = args[1].asFloat(); for (int r = 0; r < m.getRows(); ++r) m(r, c) = m(r, c) * s; return Value(m); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat; Complex s = args[1].asComplex(); for (int r = 0; r < m.getRows(); ++r) m(r, c) = m(r, c) * s; return Value(m); }
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "multiC", {"c", "scalar"}, multiCFn);

    auto addRFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r1 = static_cast<int>(std::round(args[0].asFloat())), r2 = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat; m.addRows(r1, r2, args[2].asFloat()); return Value(m); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat; m.addRows(r1, r2, args[2].asComplex()); return Value(m); }
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "addR", {"r1", "r2", "scalar"}, addRFn);

    auto addCFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int c1 = static_cast<int>(std::round(args[0].asFloat())), c2 = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) { RealMatrix m = static_cast<ObjRealMatrix*>(self.asObj())->mat; double s = args[2].asFloat(); for (int r = 0; r < m.getRows(); ++r) m(r, c1) = m(r, c1) + s * m(r, c2); return Value(m); }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) { ComplexMatrix m = static_cast<ObjComplexMatrix*>(self.asObj())->mat; Complex s = args[2].asComplex(); for (int r = 0; r < m.getRows(); ++r) m(r, c1) = m(r, c1) + s * m(r, c2); return Value(m); }
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "addC", {"c1", "c2", "scalar"}, addCFn);

    // --- 结构 ---
    auto reshapeFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat()));
        bool rowMajor = false;
        if (args.size() > 2 && !args[2].isUninit()) {
            if (!args[2].isString()) JC2_THROW(TypeError, "reshape order must be 'row' or 'col'.");
            std::string order = args[2].asString();
            if (order == "row") rowMajor = true;
            else if (order == "col") rowMajor = false;
            else JC2_THROW(ValueError, "reshape order must be 'row' or 'col'.");
        }
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.reshape(r, c, rowMajor));
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.reshape(r, c, rowMajor));
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.reshape(r, c, rowMajor));
        JC2_THROW(TypeError, "reshape() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "reshape", {"r", "c", "order"}, reshapeFn, 1);

    auto flattenFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        bool rowMajor = false;
        if (!args.empty() && !args[0].isUninit()) {
            if (!args[0].isString()) JC2_THROW(TypeError, "flatten order must be 'row' or 'col'.");
            std::string order = args[0].asString();
            if (order == "row") rowMajor = true;
            else if (order == "col") rowMajor = false;
            else JC2_THROW(ValueError, "flatten order must be 'row' or 'col'.");
        }
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.flatten(rowMajor));
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.flatten(rowMajor));
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.flatten(rowMajor));
        JC2_THROW(TypeError, "flatten() requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "flatten", {"order"}, flattenFn, 1);

    auto subFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.subMatrix(r, c));
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.subMatrix(r, c));
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.subMatrix(r, c));
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "sub", {"r", "c"}, subFn);

    auto cofFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.cofactor(r, c));
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.cofactor(r, c));
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.cofactor(r, c));
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "cof", {"r", "c"}, cofFn);

    auto AcofFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat()));
        if (self.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.algebraicCofactor(r, c));
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(self.asObj())->mat.algebraicCofactor(r, c));
        if (self.isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.algebraicCofactor(r, c));
        JC2_THROW(TypeError, "requires a matrix.");
    };
    regMethod(VM::activeVM->matrixProto, "Acof", {"r", "c"}, AcofFn);

    // --- 拼接 ---
    auto integRFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX) && args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.integR(static_cast<ObjRealMatrix*>(args[0].asObj())->mat));
        if (self.isObjType(ObjType::SYM_MATRIX) && args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.integR(static_cast<ObjSymMatrix*>(args[0].asObj())->mat));
        if (self.isObjType(ObjType::SYM_MATRIX) || args[0].isObjType(ObjType::SYM_MATRIX)) return Value(self.asSymMatrix().integR(args[0].asSymMatrix()));
        return Value(self.asComplexMatrix().integR(args[0].asComplexMatrix()));
    };
    regMethod(VM::activeVM->matrixProto, "hcat", {"B"}, integRFn);

    auto integCFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX) && args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.integC(static_cast<ObjRealMatrix*>(args[0].asObj())->mat));
        if (self.isObjType(ObjType::SYM_MATRIX) && args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.integC(static_cast<ObjSymMatrix*>(args[0].asObj())->mat));
        if (self.isObjType(ObjType::SYM_MATRIX) || args[0].isObjType(ObjType::SYM_MATRIX)) return Value(self.asSymMatrix().integC(args[0].asSymMatrix()));
        return Value(self.asComplexMatrix().integC(args[0].asComplexMatrix()));
    };
    regMethod(VM::activeVM->matrixProto, "vcat", {"B"}, integCFn);

    auto integDFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::REAL_MATRIX) && args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(self.asObj())->mat.integD(static_cast<ObjRealMatrix*>(args[0].asObj())->mat));
        if (self.isObjType(ObjType::SYM_MATRIX) && args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(self.asObj())->mat.integD(static_cast<ObjSymMatrix*>(args[0].asObj())->mat));
        if (self.isObjType(ObjType::SYM_MATRIX) || args[0].isObjType(ObjType::SYM_MATRIX)) return Value(self.asSymMatrix().integD(args[0].asSymMatrix()));
        return Value(self.asComplexMatrix().integD(args[0].asComplexMatrix()));
    };
    regMethod(VM::activeVM->matrixProto, "blkdiag", {"B"}, integDFn);

    // --- 生成器 ---
    regDefault("eye", {"r", "c"}, 1, [](const std::vector<Value>& args) -> Value {
        int r = static_cast<int>(std::round(args[0].asFloat()));
        int c = args[1].isUninit() ? r : static_cast<int>(std::round(args[1].asFloat()));
        if (r < 1 || c < 1) JC2_THROW(RuntimeError, "Size must be positive.");
        return Value(RealMatrix::identity(r, c));
    });
    regDefault("ones", {"r", "c"}, 1, [](const std::vector<Value>& args) -> Value { if (args[1].isUninit()) { int n = static_cast<int>(std::round(args[0].asFloat())); return Value(RealMatrix::ones(n, n)); } int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat())); return Value(RealMatrix::ones(r, c)); });
    regDefault("zeros", {"r", "c"}, 1, [](const std::vector<Value>& args) -> Value { if (args[1].isUninit()) { int n = static_cast<int>(std::round(args[0].asFloat())); return Value(RealMatrix::zeros(n, n)); } int r = static_cast<int>(std::round(args[0].asFloat())), c = static_cast<int>(std::round(args[1].asFloat())); return Value(RealMatrix::zeros(r, c)); });
}

// =================================================================
// [6] 矩阵分解与特征值
// =================================================================
void BuiltinRegistry::registerDecompositions() {
    auto qrFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            auto [Q, R] = static_cast<ObjRealMatrix*>(self.asObj())->mat.qrDecomposition();
            L->vec.push_back(Value(Q)); L->vec.push_back(Value(R));
        } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto [Q, R] = static_cast<ObjComplexMatrix*>(self.asObj())->mat.qrDecomposition();
            L->vec.push_back(Value(Q)); L->vec.push_back(Value(R));
        } else if (self.isObjType(ObjType::SYM_MATRIX)) {
            auto [Q, R] = static_cast<ObjSymMatrix*>(self.asObj())->mat.qr();
            L->vec.push_back(Value(Q)); L->vec.push_back(Value(R));
        } else JC2_THROW(TypeError, "requires a matrix.");
        L->is_frozen = true; return Value(L);
    };
    regMethod(VM::activeVM->matrixProto, "qr", {}, qrFn);

    auto luFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            auto res = static_cast<ObjRealMatrix*>(self.asObj())->mat.luDecomposition();
            L->vec.push_back(Value(res.L)); L->vec.push_back(Value(res.U)); L->vec.push_back(Value(res.P));
        } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto res = static_cast<ObjComplexMatrix*>(self.asObj())->mat.luDecomposition();
            L->vec.push_back(Value(res.L)); L->vec.push_back(Value(res.U)); L->vec.push_back(Value(res.P));
        } else if (self.isObjType(ObjType::SYM_MATRIX)) {
            auto [L_mat, U_mat] = static_cast<ObjSymMatrix*>(self.asObj())->mat.lu();
            L->vec.push_back(Value(L_mat)); L->vec.push_back(Value(U_mat));
        } else JC2_THROW(TypeError, "requires a matrix.");
        L->is_frozen = true; return Value(L);
    };
    regMethod(VM::activeVM->matrixProto, "lu", {}, luFn);

    auto eigFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::SYM_MATRIX)) {
            auto vals = static_cast<ObjSymMatrix*>(self.asObj())->mat.eigenvalues();
            return Value(SymMatrix(static_cast<int>(vals.size()), 1, vals));
        }
        std::vector<Complex> vals;
        if (self.isObjType(ObjType::REAL_MATRIX)) vals = computeEigenvalues(static_cast<ObjRealMatrix*>(self.asObj())->mat);
        else if (self.isObjType(ObjType::COMPLEX_MATRIX)) vals = computeEigenvalues(static_cast<ObjComplexMatrix*>(self.asObj())->mat);
        else JC2_THROW(TypeError, "requires a matrix.");
        return Value(ComplexMatrix(static_cast<int>(vals.size()), 1, vals));
    };
    regMethod(VM::activeVM->matrixProto, "eig", {}, eigFn);

    auto eigvecFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::SYM_MATRIX)) {
            auto evecs = static_cast<ObjSymMatrix*>(self.asObj())->mat.eigenvectors();
            if (evecs.empty()) return Value(SymMatrix(self.asSymMatrix().getRows(), 0));
            SymMatrix res = evecs[0].second;
            for (size_t i = 1; i < evecs.size(); ++i) {
                res = res.integR(evecs[i].second);
            }
            return Value(res);
        }
        ComplexMatrix A = self.isObjType(ObjType::REAL_MATRIX) ? static_cast<ObjRealMatrix*>(self.asObj())->mat.toComplexMatrix() : self.asComplexMatrix();
        auto vals = computeEigenvalues(A);
        return Value(computeEigenvectors(A, vals));
    };
    regMethod(VM::activeVM->matrixProto, "eigvec", {}, eigvecFn);

    auto diagFn = [](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        if (self.isObjType(ObjType::SYM_MATRIX)) {
            auto [P, D] = static_cast<ObjSymMatrix*>(self.asObj())->mat.diagonalize();
            L->vec.push_back(Value(P)); L->vec.push_back(Value(D));
        } else {
            ComplexMatrix A = self.isObjType(ObjType::REAL_MATRIX) ? static_cast<ObjRealMatrix*>(self.asObj())->mat.toComplexMatrix() : self.asComplexMatrix();
            auto [P, D] = diagonalize(A);
            L->vec.push_back(Value(P)); L->vec.push_back(Value(D));
        }
        L->is_frozen = true; return Value(L);
    };
    regMethod(VM::activeVM->matrixProto, "diag", {}, diagFn);
}

// =================================================================
// [7] 线性方程组
// =================================================================
void BuiltinRegistry::registerLinearSolvers() {
    auto lsolveFn = [](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();

        ObjDict* d = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(d);
        auto setField = [&](const std::string& k, Value v) {
            Value key(k);
            d->set(key, v);
        };

        if (self.isObjType(ObjType::SYM_MATRIX) || args[0].isObjType(ObjType::SYM_MATRIX)) {
            SymMatrix A = self.asSymMatrix();
            SymMatrix b = args[0].asSymMatrix();
            try {
                SymMatrix x = A.solve(b);
                setField("status", Value("unique"));
                setField("solution", Value(x));
            } catch (const std::exception& e) {
                setField("status", Value("error"));
                setField("message", Value(std::string(e.what())));
            }
            return Value(d);
        }

        ComplexMatrix A = self.asComplexMatrix(), b = args[0].asComplexMatrix();
        if (A.getRows() != b.getRows()) JC2_THROW(MathError, "Row count mismatch (" + std::to_string(A.getRows()) + " vs " + std::to_string(b.getRows()) + ").");
        if (b.getCols() != 1) JC2_THROW(MathError, "b must be Nx1.");
        int n = A.getCols();
        ComplexMatrix aug = A.integR(b);
        int rankA = A.rank(), rankAug = aug.rank();

        if (rankA != rankAug) {
            ComplexMatrix AH = A.conjugateTranspose();
            ComplexMatrix nA = AH * A, nb = AH * b;
            ComplexMatrix a2 = nA.integR(nb);
            auto [r2, s2] = a2.gaussianElimination();
            int n2 = nA.getCols();
            std::vector<Complex> sol(n2);
            for (int i = 0; i < n2; ++i) sol[i] = r2(i, n2);
            ComplexMatrix approx(n2, 1, sol);
            ComplexMatrix residual = b - A * approx;
            setField("status", Value("least_squares"));
            setField("approx", Value(approx));
            setField("residual", Value(residual));
            return Value(d);
        }

        auto [rref, swaps] = aug.gaussianElimination();
        std::vector<int> pivotCols;
        for (int i = 0; i < A.getRows(); ++i) {
            for (int j = 0; j < n; ++j) {
                if (!ComplexMatrix::isEssentiallyZero(rref(i, j))) {
                    pivotCols.push_back(j);
                    break;
                }
            }
        }
        std::vector<Complex> particular(n, Complex(0, 0));
        for (int p = 0; p < static_cast<int>(pivotCols.size()); ++p) {
            particular[pivotCols[p]] = rref(p, n);
        }
        ComplexMatrix partMat(n, 1, particular);

        if (rankA == n) {
            setField("status", Value("unique"));
            setField("solution", Value(partMat));
        } else {
            setField("status", Value("infinite"));
            setField("particular", Value(partMat));
            setField("basis", Value(A.nullSpace()));
        }
        return Value(d);
    };
    regMethod(VM::activeVM->matrixProto, "lsolve", {"b"}, lsolveFn);

    auto lstsqFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); ComplexMatrix A = self.asComplexMatrix(), b = args[0].asComplexMatrix(); ComplexMatrix AH = A.conjugateTranspose(); ComplexMatrix aug = (AH * A).integR(AH * b); auto [rref, sw] = aug.gaussianElimination(); int n = (AH * A).getCols(); std::vector<Complex> sol(n); for (int i = 0; i < n; ++i) sol[i] = rref(i, n); return Value(ComplexMatrix(n, 1, sol)); };
    regMethod(VM::activeVM->matrixProto, "lstsq", {"b"}, lstsqFn);

    auto residualFn = [](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); return Value(args[1].asComplexMatrix() - self.asComplexMatrix() * args[0].asComplexMatrix()); };
    regMethod(VM::activeVM->matrixProto, "residual", {"x", "b"}, residualFn);
}

// =================================================================
// [8] 向量引擎
// =================================================================
void BuiltinRegistry::registerVectors() {
    auto assertVec = [](const Value& v, const std::string& f) { if (v.isObjType(ObjType::REAL_MATRIX)) { if (static_cast<ObjRealMatrix*>(v.asObj())->mat.getCols() != 1) JC2_THROW(TypeError, f + "() expects Nx1 column vector."); } else if (v.isObjType(ObjType::COMPLEX_MATRIX)) { if (static_cast<ObjComplexMatrix*>(v.asObj())->mat.getCols() != 1) JC2_THROW(TypeError, f + "() expects Nx1 column vector."); } else JC2_THROW(TypeError, f + "() requires a matrix."); };

    auto dimFn = [assertVec](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        if (self.isObjType(ObjType::LIST))
            return Value::fromInt32(static_cast<int32_t>(static_cast<ObjList*>(self.asObj())->vec.size()));
        assertVec(self, "dim");
        if (self.isObjType(ObjType::REAL_MATRIX))
            return Value::fromInt32(static_cast<ObjRealMatrix*>(self.asObj())->mat.getRows());
        return Value::fromInt32(static_cast<ObjComplexMatrix*>(self.asObj())->mat.getRows());
    };
    regMethod(VM::activeVM->listProto, "dim", {}, dimFn);
    regMethod(VM::activeVM->matrixProto, "dim", {}, dimFn);

    auto dotFn = [assertVec](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        assertVec(self, "dot");
        assertVec(args[0], "dot");
        bool allReal = self.isObjType(ObjType::REAL_MATRIX) && args[0].isObjType(ObjType::REAL_MATRIX);
        if (allReal) {
            RealMatrix a = self.asRealMatrix(), b = args[0].asRealMatrix();
            if (a.getRows() != b.getRows()) JC2_THROW(MathError, "Dimension mismatch (" + std::to_string(a.getRows()) + " vs " + std::to_string(b.getRows()) + ").");
            double sum = 0.0;
            for (int i = 0; i < a.getRows(); ++i) sum += a(i, 0) * b(i, 0);
            return Value(sum);
        }
        ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix();
        if (a.getRows() != b.getRows()) JC2_THROW(MathError, "Dimension mismatch (" + std::to_string(a.getRows()) + " vs " + std::to_string(b.getRows()) + ").");
        return Value((a.conjugateTranspose() * b)(0, 0));
    };
    regMethod(VM::activeVM->matrixProto, "dot", {"b"}, dotFn);

    auto vnormFn = [assertVec](const std::vector<Value>&) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "vnorm"); ComplexMatrix v = self.asComplexMatrix(); return Value(std::sqrt((v.conjugateTranspose() * v)(0, 0).real)); };
    regMethod(VM::activeVM->matrixProto, "vnorm", {}, vnormFn);

    auto normalizeFn = [assertVec](const std::vector<Value>&) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "normalize"); ComplexMatrix v = self.asComplexMatrix(); double len = std::sqrt((v.conjugateTranspose() * v)(0, 0).real); if (len == 0.0) JC2_THROW(MathError, "Cannot normalize a zero vector."); return Value(v / Complex(len)); };
    regMethod(VM::activeVM->matrixProto, "normalize", {}, normalizeFn);

    auto crossFn = [assertVec](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        assertVec(self, "cross");
        assertVec(args[0], "cross");
        bool allReal = self.isObjType(ObjType::REAL_MATRIX) && args[0].isObjType(ObjType::REAL_MATRIX);
        if (allReal) {
            RealMatrix a = self.asRealMatrix(), b = args[0].asRealMatrix();
            if (a.getRows() != 3 || b.getRows() != 3) JC2_THROW(MathError, "Cross product is 3D only.");
            std::vector<double> r = {
                a(1, 0) * b(2, 0) - a(2, 0) * b(1, 0),
                a(2, 0) * b(0, 0) - a(0, 0) * b(2, 0),
                a(0, 0) * b(1, 0) - a(1, 0) * b(0, 0)
            };
            return Value(RealMatrix(3, 1, r));
        }
        ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix();
        if (a.getRows() != 3 || b.getRows() != 3) JC2_THROW(MathError, "Cross product is 3D only.");
        std::vector<Complex> r = {
            a(1, 0) * b(2, 0) - a(2, 0) * b(1, 0),
            a(2, 0) * b(0, 0) - a(0, 0) * b(2, 0),
            a(0, 0) * b(1, 0) - a(1, 0) * b(0, 0)
        };
        return Value(ComplexMatrix(3, 1, r));
    };
    regMethod(VM::activeVM->matrixProto, "cross", {"b"}, crossFn);

    auto angleFn = [assertVec](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "angle"); assertVec(args[0], "angle"); ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix(); double nA = std::sqrt((a.conjugateTranspose()*a)(0,0).real), nB = std::sqrt((b.conjugateTranspose()*b)(0,0).real); if (nA == 0.0 || nB == 0.0) JC2_THROW(MathError, "Zero vector."); double ct = (a.conjugateTranspose()*b)(0,0).real/(nA*nB); ct = std::max(-1.0, std::min(1.0, ct)); return Value(std::acos(ct)); };
    regMethod(VM::activeVM->matrixProto, "angle", {"b"}, angleFn);

    auto sprojFn = [assertVec](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "sproj"); assertVec(args[0], "sproj"); ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix(); double nB = std::sqrt((b.conjugateTranspose()*b)(0,0).real); if (nB == 0.0) JC2_THROW(MathError, "Zero vector."); return Value((a.conjugateTranspose()*b)(0,0).real/nB); };
    regMethod(VM::activeVM->matrixProto, "sproj", {"b"}, sprojFn);

    auto vprojFn = [assertVec](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "vproj"); assertVec(args[0], "vproj"); ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix(); Complex dBB = (b.conjugateTranspose()*b)(0,0); if (dBB.real == 0.0 && dBB.imag == 0.0) JC2_THROW(MathError, "Zero vector."); return Value(b * ((a.conjugateTranspose()*b)(0,0)/dBB)); };
    regMethod(VM::activeVM->matrixProto, "vproj", {"b"}, vprojFn);

    auto tripleFn = [assertVec](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        assertVec(self, "triple");
        assertVec(args[0], "triple");
        assertVec(args[1], "triple");
        bool allReal = self.isObjType(ObjType::REAL_MATRIX) &&
                       args[0].isObjType(ObjType::REAL_MATRIX) &&
                       args[1].isObjType(ObjType::REAL_MATRIX);
        if (allReal) {
            RealMatrix a = self.asRealMatrix(), b = args[0].asRealMatrix(), c = args[1].asRealMatrix();
            if (a.getRows() != 3 || b.getRows() != 3 || c.getRows() != 3) JC2_THROW(MathError, "3D only.");
            double bc0 = b(1, 0) * c(2, 0) - b(2, 0) * c(1, 0);
            double bc1 = b(2, 0) * c(0, 0) - b(0, 0) * c(2, 0);
            double bc2 = b(0, 0) * c(1, 0) - b(1, 0) * c(0, 0);
            return Value(a(0, 0) * bc0 + a(1, 0) * bc1 + a(2, 0) * bc2);
        }
        ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix(), c = args[1].asComplexMatrix();
        if (a.getRows() != 3 || b.getRows() != 3 || c.getRows() != 3) JC2_THROW(MathError, "3D only.");
        std::vector<Complex> bc = {
            b(1, 0) * c(2, 0) - b(2, 0) * c(1, 0),
            b(2, 0) * c(0, 0) - b(0, 0) * c(2, 0),
            b(0, 0) * c(1, 0) - b(1, 0) * c(0, 0)
        };
        return Value(a(0, 0) * bc[0] + a(1, 0) * bc[1] + a(2, 0) * bc[2]);
    };
    regMethod(VM::activeVM->matrixProto, "triple", {"b", "c"}, tripleFn);

    auto isperpFn = [assertVec](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "isperp"); assertVec(args[0], "isperp"); ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix(); double innerScale = a.norm()*b.norm(); return Value(Tol::clean((a.conjugateTranspose()*b)(0,0).modulus(), innerScale)==0.0); };
    regMethod(VM::activeVM->matrixProto, "isperp", {"b"}, isperpFn);

    auto isparallelFn = [assertVec](const std::vector<Value>& args) -> Value { Value self = helpers::nativeSelfStack.back(); assertVec(self, "isparallel"); assertVec(args[0], "isparallel"); ComplexMatrix a = self.asComplexMatrix(), b = args[0].asComplexMatrix(); return Value(a.integR(b).rank()<=1); };
    regMethod(VM::activeVM->matrixProto, "isparallel", {"b"}, isparallelFn);
}

// =================================================================
// [9] 数论
// =================================================================

}  // namespace jc
