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

void BuiltinRegistry::registerMath() {

    auto regMath = [&](const std::string& name, std::vector<std::string> paramNames, int defaultCount, NativeCallable fn,
                       TypeSig returnType = TypeSig::of({ BuiltinType::FLOAT, BuiltinType::COMPLEX })) {
        regDefault(name, std::move(paramNames), defaultCount, [name, fn](const std::vector<Value>& args) -> Value {
            // 扫描：是否有任何参数是符号表达式？
            bool hasSymbolic = false;
            for (const auto& a : args) {
                if (!a.isUninit() && a.isSymbolic()) { hasSymbolic = true; break; }
            }
            // 如果有，将所有参数统一提升为 SymExpr，打包成 SymFunc 节点
            if (hasSymbolic) {
                std::vector<SymNode*> symArgs;
                symArgs.reserve(args.size());
                for (const auto& a : args) {
                    if (!a.isUninit()) symArgs.push_back(a.asSymbolic().ptr);
                }
                // 在构建 AST 时直接将根式转换为分数幂，统一底层数学表达
                if (name == "sqrt" && symArgs.size() == 1) {
                    return Value(SymExpr(symArgs[0]) ^ SymExpr(Fraction(1, 2)));
                }
                if (name == "sqrtf" && symArgs.size() == 1) {
                    return Value(SymExpr(symArgs[0]) ^ SymExpr(0.5));
                }
                if (name == "cbrt" && symArgs.size() == 1) {
                    return Value(SymExpr(symArgs[0]) ^ SymExpr(Fraction(1, 3)));
                }
                if (name == "cbrtf" && symArgs.size() == 1) {
                    return Value(SymExpr(symArgs[0]) ^ SymExpr(1.0 / 3.0));
                }
                if (name == "root" && symArgs.size() == 2) {
                    return Value(SymExpr(symArgs[0]) ^ (SymExpr(BigInt(1)) / SymExpr(symArgs[1])));
                }
                if (name == "rootf" && symArgs.size() == 2) {
                    return Value(SymExpr(symArgs[0]) ^ (SymExpr(1.0) / SymExpr(symArgs[1])));
                }
                return Value(SymExpr::makeFunc(name, std::move(symArgs)));
            }
            // 否则正常执行数值计算
            return fn(args);
            }, "", {}, "", 0, {}, {}, returnType);
        };

    // 我们在此插入您要求的常量工厂和泛类型构造：
    // 注意：这里只注册 **函数形式** 的常量工厂。π/e 的常量是 math.PI / math.E，
    // 函数形式是 math.pi() / math.e()；全局 pi() 已移除。
    // 虚数单位不在此注册：`i`/`I` 是启动时由 main.cpp setGlobal 建立的**全局常量**
    // （并有 `3i` 字面量语法），再注册一个 0 参函数 `i()` 会被该常量遮蔽而永远不可达
    // （调用只会抛 "Target is not callable"），故已删除。
    regModule(math_ns, "pi", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(3.14159265358979323846);
        }, {});
    regModule(math_ns, "e", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(2.71828182845904523536);
        }, {});
    // ★ 非有限值构造函数：语言层面禁止除零（0/0、1.0/0.0 均抛 MathError），
    //   因此 NaN 无法由算术产生，必须提供显式构造，否则 isnan/isinf 不可达。
    //   （Inf 还可能由上溢产生，如 exp(1000.0)；但 NaN 没有任何其它产生途径。）
    reg("nan", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(std::numeric_limits<double>::quiet_NaN());
        }, {});
    reg("inf", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(std::numeric_limits<double>::infinity());
        }, {});
    regMath("sin", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matSin());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matSin());
        if (args[0].isComplex()) return Value(sin(args[0].asComplex()));
        return Value(std::sin(args[0].asFloat()));
    });
    regMath("cos", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matCos());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matCos());
        if (args[0].isComplex()) return Value(cos(args[0].asComplex()));
        return Value(std::cos(args[0].asFloat()));
    });
    regMath("tan", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matTan());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matTan());
        if (args[0].isComplex()) return Value(tan(args[0].asComplex()));
        return Value(std::tan(args[0].asFloat()));
    });
    regMath("exp", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matExp());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matExp());
        if (args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.exp());
        if (args[0].isComplex()) return Value(exp(args[0].asComplex()));
        return Value(std::exp(args[0].asFloat()));
    });
    regMath("sinh", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matSinh());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matSinh());
        if (args[0].isComplex()) return Value(sinh(args[0].asComplex()));
        return Value(std::sinh(args[0].asFloat()));
    });
    regMath("cosh", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matCosh());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matCosh());
        if (args[0].isComplex()) return Value(cosh(args[0].asComplex()));
        return Value(std::cosh(args[0].asFloat()));
    });
    regMath("tanh", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matTanh());
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matTanh());
        if (args[0].isComplex()) return Value(tanh(args[0].asComplex()));
        return Value(std::tanh(args[0].asFloat()));
    });
    regMath("cot", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) {
            auto m = static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matTan();
            std::vector<double> flat = m.rawData();
            for(auto& v : flat) v = 1.0 / v;
            return Value(RealMatrix(m.getRows(), m.getCols(), flat));
        }
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) {
            auto m = static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matTan();
            std::vector<Complex> flat = m.rawData();
            for(auto& v : flat) v = Complex(1.0, 0.0) / v;
            return Value(ComplexMatrix(m.getRows(), m.getCols(), flat));
        }
        if (args[0].isComplex()) return Value(Complex(1.0, 0.0) / tan(args[0].asComplex()));
        return Value(1.0 / std::tan(args[0].asFloat()));
    });
    regMath("sec", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) {
            auto m = static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matCos();
            std::vector<double> flat = m.rawData();
            for(auto& v : flat) v = 1.0 / v;
            return Value(RealMatrix(m.getRows(), m.getCols(), flat));
        }
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) {
            auto m = static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matCos();
            std::vector<Complex> flat = m.rawData();
            for(auto& v : flat) v = Complex(1.0, 0.0) / v;
            return Value(ComplexMatrix(m.getRows(), m.getCols(), flat));
        }
        if (args[0].isComplex()) return Value(Complex(1.0, 0.0) / cos(args[0].asComplex()));
        return Value(1.0 / std::cos(args[0].asFloat()));
    });
    regMath("csc", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) {
            auto m = static_cast<ObjRealMatrix*>(args[0].asObj())->mat.matSin();
            std::vector<double> flat = m.rawData();
            for(auto& v : flat) v = 1.0 / v;
            return Value(RealMatrix(m.getRows(), m.getCols(), flat));
        }
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) {
            auto m = static_cast<ObjComplexMatrix*>(args[0].asObj())->mat.matSin();
            std::vector<Complex> flat = m.rawData();
            for(auto& v : flat) v = Complex(1.0, 0.0) / v;
            return Value(ComplexMatrix(m.getRows(), m.getCols(), flat));
        }
        if (args[0].isComplex()) return Value(Complex(1.0, 0.0) / sin(args[0].asComplex()));
        return Value(1.0 / std::sin(args[0].asFloat()));
    });

    regMath("log", {"x", "base"}, 1, [](const std::vector<Value>& args) -> Value {
        if (args[1].isUninit()) {
            if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(matLog(static_cast<ObjRealMatrix*>(args[0].asObj())->mat));
            if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(matLog(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat));
            if (args[0].isComplex()) return Value(log(args[0].asComplex()));
            double x = args[0].asFloat();
            if (x == 0) JC2_THROW(MathError, "Logarithm of zero.");
            if (x < 0) return Value(log(Complex(x, 0.0)));
            return Value(std::log(x));
        }
        if (args[0].isComplex() || args[1].isComplex()) {
            Complex x = args[0].asComplex(), base = args[1].asComplex();
            return Value(log(x) / log(base));
        }
        double x = args[0].asFloat(), base = args[1].asFloat();
        if (x == 0 || base == 0) JC2_THROW(MathError, "Logarithm of zero.");
        if (base == 1) JC2_THROW(MathError, "Logarithm base cannot be 1.");
        if (x < 0 || base < 0) {
            return Value(log(Complex(x, 0.0)) / log(Complex(base, 0.0)));
        }
        return Value(std::log(x) / std::log(base));
    });

    regMath("ln", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::REAL_MATRIX)) return Value(matLog(static_cast<ObjRealMatrix*>(args[0].asObj())->mat));
        if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) return Value(matLog(static_cast<ObjComplexMatrix*>(args[0].asObj())->mat));
        if (args[0].isComplex()) return Value(log(args[0].asComplex()));
        double x = args[0].asFloat();
        if (x == 0) JC2_THROW(MathError, "Logarithm of zero.");
        if (x < 0) return Value(log(Complex(x, 0.0)));
        return Value(std::log(x));
    });

    regMath("sqrt", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        return args[0] ^ Value(Fraction(1, 2));
    });

    regMath("sqrtf", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        Value res = args[0] ^ Value(0.5);
        if (res.isObjType(ObjType::REAL_MATRIX) || res.isObjType(ObjType::COMPLEX_MATRIX)) return res;
        return res.isComplex() ? Value(res.asComplex()) : Value(res.asFloat());
    });

    regMath("cbrt", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        return args[0] ^ Value(Fraction(1, 3));
    });

    regMath("cbrtf", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        Value res = args[0] ^ Value(1.0 / 3.0);
        if (res.isObjType(ObjType::REAL_MATRIX) || res.isObjType(ObjType::COMPLEX_MATRIX)) return res;
        return res.isComplex() ? Value(res.asComplex()) : Value(res.asFloat());
    });

    reg("matpow", { 2 }, [](const std::vector<Value>& args) -> Value {
        return Value(matPow(args[0].asComplexMatrix(), args[1].asComplexMatrix()));
    }, {"A", "B"});

    regMath("asin", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isComplex()) return Value(asin(args[0].asComplex()));
        double x = args[0].asFloat();
        if (x < -1.0 || x > 1.0) return Value(asin(Complex(x, 0.0)));
        return Value(std::asin(x));
    });
    regMath("acos", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isComplex()) return Value(acos(args[0].asComplex()));
        double x = args[0].asFloat();
        if (x < -1.0 || x > 1.0) return Value(acos(Complex(x, 0.0)));
        return Value(std::acos(x));
    });
    regMath("atan", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isComplex()) return Value(atan(args[0].asComplex()));
        return Value(std::atan(args[0].asFloat()));
    });
    regMath("atan2", {"y", "x"}, 0, [](const std::vector<Value>& args) -> Value {
        return Value(std::atan2(args[0].asFloat(), args[1].asFloat()));
        });

    regMath("asinh", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isComplex()) {
            Complex z = args[0].asComplex();
            return Value(log(z + sqrt(z * z + Complex(1.0, 0.0))));
        }
        return Value(std::asinh(args[0].asFloat()));
    });
    regMath("acosh", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isComplex()) {
            Complex z = args[0].asComplex();
            return Value(log(z + sqrt(z * z - Complex(1.0, 0.0))));
        }
        double x = args[0].asFloat();
        if (x < 1.0) {
            Complex z(x, 0.0);
            return Value(log(z + sqrt(z * z - Complex(1.0, 0.0))));
        }
        return Value(std::acosh(x));
    });
    regMath("atanh", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isComplex()) {
            Complex z = args[0].asComplex();
            return Value(Complex(0.5, 0.0) * log((Complex(1.0, 0.0) + z) / (Complex(1.0, 0.0) - z)));
        }
        double x = args[0].asFloat();
        if (x <= -1.0 || x >= 1.0) {
            Complex z(x, 0.0);
            return Value(Complex(0.5, 0.0) * log((Complex(1.0, 0.0) + z) / (Complex(1.0, 0.0) - z)));
        }
        return Value(std::atanh(x));
    });

    regMath("erf", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        return Value(std::erf(args[0].asFloat()));
        });
    // 通用高精度数值积分器 (Simpson's 1/3 Rule)
    auto numInteg = [](auto f, double a, double b) -> double {
        int n = std::max(1000, static_cast<int>(std::abs(b - a) * 1000));
        if (n % 2 != 0) n++;
        if (n > 100000) n = 100000; // 限制最大迭代次数防止卡死
        double h = (b - a) / n;
        double sum = f(a) + f(b);
        for (int i = 1; i < n; i += 2) { jc::checkInterrupt(); sum += 4 * f(a + i * h); }
        for (int i = 2; i < n - 1; i += 2) { jc::checkInterrupt(); sum += 2 * f(a + i * h); }
        return sum * h / 3.0;
    };

    regMath("fresnel_s", {"x"}, 0, [numInteg](const std::vector<Value>& args) -> Value {
        double x = args[0].asFloat();
        return Value(numInteg([](double t) { return std::sin(1.57079632679489661923 * t * t); }, 0.0, x));
        });
    regMath("fresnel_c", {"x"}, 0, [numInteg](const std::vector<Value>& args) -> Value {
        double x = args[0].asFloat();
        return Value(numInteg([](double t) { return std::cos(1.57079632679489661923 * t * t); }, 0.0, x));
        });
    regMath("Si", {"x"}, 0, [numInteg](const std::vector<Value>& args) -> Value {
        double x = args[0].asFloat();
        return Value(numInteg([](double t) { return t == 0.0 ? 1.0 : std::sin(t) / t; }, 0.0, x));
        });
    regMath("Ci", {"x"}, 0, [numInteg](const std::vector<Value>& args) -> Value {
        double x = args[0].asFloat();
        if (x <= 0.0) JC2_THROW(MathError, "Ci(x) is only real for x > 0.");
        double gamma = 0.577215664901532860606; // Euler-Mascheroni constant
        return Value(gamma + std::log(x) + numInteg([](double t) { return t == 0.0 ? 0.0 : (std::cos(t) - 1.0) / t; }, 0.0, x));
        });
    regMath("Ei", {"x"}, 0, [numInteg](const std::vector<Value>& args) -> Value {
        double x = args[0].asFloat();
        if (x == 0.0) JC2_THROW(MathError, "Ei(0) is undefined.");
        double gamma = 0.577215664901532860606; // Euler-Mascheroni constant
        return Value(gamma + std::log(std::abs(x)) + numInteg([](double t) { return t == 0.0 ? 1.0 : (std::exp(t) - 1.0) / t; }, 0.0, x));
        });
    regMath("Li", {"x"}, 0, [numInteg](const std::vector<Value>& args) -> Value {
        double x = args[0].asFloat();
        if (x <= 0.0 || x == 1.0) JC2_THROW(MathError, "Li(x) is defined for x > 0 and x != 1.");
        double lnx = std::log(x);
        double gamma = 0.577215664901532860606;
        return Value(gamma + std::log(std::abs(lnx)) + numInteg([](double t) { return t == 0.0 ? 1.0 : (std::exp(t) - 1.0) / t; }, 0.0, lnx));
        });

    regMath("abs", {"x"}, 0, [](const std::vector<Value>& args) -> Value {
        if (args[0].isInt32()) {
            // ★ int32 必须显式处理，否则落到下面 std::abs(asFloat()) 而变成浮点。
            //   同族的 round/floor/ceil/trunc/sgn 都走 Value(BigInt(...))，abs 曾漏掉
            //   这一支：abs(1) → 1.0 而 round(1) → 1，同一语言两种口径。
            //   经 BigInt 取值，INT32_MIN 取绝对值不会溢出。
            return Value(BigInt(args[0].asInt32()).abs());
        }
        if (args[0].isObjType(ObjType::BIGINT)) return Value(static_cast<ObjBigInt*>(args[0].asObj())->num.abs());
        if (args[0].isComplex()) return Value(args[0].asComplex().modulus());
        if (args[0].isObjType(ObjType::FRACTION)) return Value(static_cast<ObjFraction*>(args[0].asObj())->frac.abs());
        return Value(std::abs(args[0].asFloat()));
        });

    regMath("pow", {"x", "y"}, 0, [](const std::vector<Value>& args) -> Value {
        return args[0] ^ args[1];
    });

    regMath("root", {"x", "y"}, 0, [](const std::vector<Value>& args) -> Value {
        return args[0] ^ (Value(BigInt(1)) / args[1]);
    });

    regMath("rootf", {"x", "y"}, 0, [](const std::vector<Value>& args) -> Value {
        Value res = args[0] ^ (Value(1.0) / args[1]);
        if (res.isObjType(ObjType::REAL_MATRIX) || res.isObjType(ObjType::COMPLEX_MATRIX)) return res;
        return res.isComplex() ? Value(res.asComplex()) : Value(res.asFloat());
    });

    // 通用取整分发器
    auto roundDispatch = [](const std::vector<Value>& args, const std::string& name,
        std::function<double(double)> baseFn) -> Value {
            (void)name;
            int n = 0;
            bool hasN = !args[1].isUninit();
            if (hasN) n = static_cast<int>(std::round(args[1].asFloat()));
            double factor = std::pow(10.0, n);
            auto fn = [baseFn, factor](double x) -> double { return baseFn(x * factor) / factor; };
            if (args[0].isComplex()) {
                const Complex& c = args[0].asComplex();
                Complex result(fn(c.real), fn(c.imag));
                if (result.imag == 0.0) {
                    if (!hasN || n <= 0) return Value(BigInt(static_cast<int64_t>(result.real)));
                    return Value(result.real);
                }
                return Value(result);
            }
            if (args[0].isObjType(ObjType::REAL_MATRIX)) {
                const RealMatrix& m = static_cast<ObjRealMatrix*>(args[0].asObj())->mat;
                std::vector<double> flat;
                flat.reserve(static_cast<size_t>(m.getRows()) * m.getCols());
                for (int i = 0; i < m.getRows(); ++i)
                    for (int j = 0; j < m.getCols(); ++j)
                        flat.push_back(fn(m(i, j)));
                return Value(RealMatrix(m.getRows(), m.getCols(), flat));
            }
            if (args[0].isObjType(ObjType::COMPLEX_MATRIX)) {
                const ComplexMatrix& m = static_cast<ObjComplexMatrix*>(args[0].asObj())->mat;
                std::vector<Complex> flat;
                flat.reserve(static_cast<size_t>(m.getRows()) * m.getCols());
                for (int i = 0; i < m.getRows(); ++i)
                    for (int j = 0; j < m.getCols(); ++j)
                        flat.push_back(Complex(fn(m(i, j).real), fn(m(i, j).imag)));
                return Value(ComplexMatrix(m.getRows(), m.getCols(), flat));
            }
            double result = fn(args[0].asFloat());
            if (!hasN || n <= 0) return Value(BigInt(static_cast<int64_t>(result)));
            return Value(result);
        };

    regMath("round", {"x", "n"}, 1, [roundDispatch](const std::vector<Value>& args) -> Value { return roundDispatch(args, "round", [](double x) { return std::round(x); }); });
    regMath("floor", {"x", "n"}, 1, [roundDispatch](const std::vector<Value>& args) -> Value { return roundDispatch(args, "floor", [](double x) { return std::floor(x); }); });
    regMath("ceil", {"x", "n"}, 1, [roundDispatch](const std::vector<Value>& args) -> Value { return roundDispatch(args, "ceil", [](double x) { return std::ceil(x); }); });
    regMath("trunc", {"x", "n"}, 1, [roundDispatch](const std::vector<Value>& args) -> Value { return roundDispatch(args, "trunc", [](double x) { return std::trunc(x); }); });

    regMath("sgn", {"x"}, 0, [](const std::vector<Value>& args) -> Value { double x = args[0].asFloat(); return Value::fromInt32(x > 0 ? 1 : (x < 0 ? -1 : 0)); });
    regMath("deg", {"x"}, 0, [](const std::vector<Value>& args) -> Value { return Value(args[0].asFloat() / Complex::PI * 180.0); });
    regMath("rad", {"x"}, 0, [](const std::vector<Value>& args) -> Value { return Value(args[0].asFloat() / 180.0 * Complex::PI); });

    reg("idiv", { 2 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isBigInt() && args[1].isBigInt()) {
            BigInt a = args[0].asBigInt(), b = args[1].asBigInt();
            if (b.isZero()) JC2_THROW(MathError, "Division by zero.");
            return Value(a / b);
        }
        double a = args[0].asFloat(), b = args[1].asFloat();
        if (b == 0.0) JC2_THROW(MathError, "Division by zero.");
        return Value(BigInt(static_cast<int64_t>(std::trunc(a / b))));
    }, {"a", "b"});

}

// =================================================================
// [2] 复数属性
// =================================================================
void BuiltinRegistry::registerComplex() {
    reg("Re", { 1 }, [](const std::vector<Value>& args) -> Value { if (args[0].isComplex()) return Value(args[0].asComplex().real); return args[0]; }, {"z"});
    reg("Im", { 1 }, [](const std::vector<Value>& args) -> Value { if (args[0].isComplex()) return Value(args[0].asComplex().imag); return Value(0.0); }, {"z"});
    reg("arg", { 1 }, [](const std::vector<Value>& args) -> Value { if (args[0].isComplex()) return Value(args[0].asComplex().argument()); return Value(args[0].asFloat() >= 0 ? 0.0 : Complex::PI); }, {"z"});
    reg("conj", { 1 }, [](const std::vector<Value>& args) -> Value { if (args[0].isComplex()) return Value(args[0].asComplex().conjugate()); return args[0]; }, {"z"});
}

// =================================================================
// [3] 分数
// =================================================================
void BuiltinRegistry::registerFraction() {
    reg("frac", { 2 }, [](const std::vector<Value>& args) -> Value {
        BigInt n = args[0].isBigInt() ? args[0].asBigInt() : BigInt(static_cast<int64_t>(std::round(args[0].asFloat())));
        BigInt d = args[1].isBigInt() ? args[1].asBigInt() : BigInt(static_cast<int64_t>(std::round(args[1].asFloat())));
        return Value(Fraction(n, d));
    }, {"n", "d"});
    reg("toFrac", { 1 }, [](const std::vector<Value>& args) -> Value {
        Value v = args[0];
        if (v.isInt32() || v.isBigInt()) return v;
        Fraction f;
        if (v.isObjType(ObjType::FRACTION)) {
            f = static_cast<ObjFraction*>(v.asObj())->frac;
        } else {
            f = Fraction::fromFloat(v.asFloat());
        }
        if (f.getDen() == BigInt(1)) return Value(f.getNum());
        return Value(f);
    }, {"x"});
    reg("num", { 1 }, [](const std::vector<Value>& args) -> Value { if (args[0].isObjType(ObjType::FRACTION)) return Value(static_cast<ObjFraction*>(args[0].asObj())->frac.getNum()); return args[0]; }, {"f"});
    reg("den", { 1 }, [](const std::vector<Value>& args) -> Value { if (args[0].isObjType(ObjType::FRACTION)) return Value(static_cast<ObjFraction*>(args[0].asObj())->frac.getDen()); return Value(1.0); }, {"f"});
}

// =================================================================
// [4] 多项式求解
// =================================================================
void BuiltinRegistry::registerPolySolver() {
    auto evalFunc = [](const Value& f, double x) -> double {
        return safeCallValue(f, { Value(x) }).asFloat();
    };

    regModuleDefault(math_ns, "solve", {"f", "x0"}, 0, [evalFunc](const std::vector<Value>& args) -> Value {
        if (!isCallableValue(args[0])) JC2_THROW(TypeError, "solve() expects a callable f.");
        {
            Value f = args[0];
            const double x0 = args[1].asFloat();
            double x = x0;
            double h = 1e-5;
            auto evalSafe = [&](double xx, double& out) -> bool {
                try {
                    out = evalFunc(f, xx);
                    return true;
                } catch (const EngineInterruptError&) {
                    throw;
                } catch (...) {
                    return false;
                }
            };
            double y = 0.0;
            if (!evalSafe(x, y))
                JC2_THROW(MathError, "solve(): f is undefined at the initial guess.");

            // 牛顿失败后，围绕初值向外扫描变号区间并用二分法兜底。
            auto bracketRoot = [&](double& root) -> bool {
                double y0 = 0.0;
                if (!evalSafe(x0, y0)) return false;
                const double dx = std::max(1e-3, 0.05 * (std::abs(x0) + 1.0));
                for (int dir : {1, -1}) {
                    double prevX = x0, prevY = y0;
                    for (int k = 1; k <= 2000; ++k) {
                        double cur = x0 + dir * dx * k;
                        double yc = 0.0;
                        if (!evalSafe(cur, yc)) continue;
                        if (prevY == 0.0) { root = prevX; return true; }
                        if ((prevY < 0.0) != (yc < 0.0)) {
                            double a = prevX, b = cur, fa = prevY;
                            for (int j = 0; j < 200; ++j) {
                                double mid = (a + b) / 2.0;
                                double fm = 0.0;
                                if (!evalSafe(mid, fm)) return false;
                                if (std::abs(fm) < 1e-12 * (1.0 + std::abs(mid))) { root = mid; return true; }
                                if ((fa < 0.0) != (fm < 0.0)) { b = mid; }
                                else { a = mid; fa = fm; }
                            }
                            root = (a + b) / 2.0;
                            return true;
                        }
                        prevX = cur;
                        prevY = yc;
                    }
                }
                return false;
            };

            for (int i = 0; i < 1000; ++i) {
                jc::checkInterrupt();
                if (Tol::clean(y, std::max(1.0, std::abs(x)), 1e7) == 0.0) return Value(x);
                double yp = 0.0, ym = 0.0;
                bool okp = evalSafe(x + h, yp);
                bool okm = evalSafe(x - h, ym);
                double df = 0.0;
                if (okp && okm) df = (yp - ym) / (2 * h);
                else if (okp) df = (yp - y) / h;
                else if (okm) df = (y - ym) / h;
                else {
                    double root = 0.0;
                    if (bracketRoot(root)) return Value(root);
                    JC2_THROW(MathError, "solve(): f is undefined around the current iterate.");
                }
                if (df == 0.0) { x += 1e-4; if (!evalSafe(x, y)) { double root = 0.0; if (bracketRoot(root)) return Value(root); JC2_THROW(MathError, "solve(): f is undefined near the current iterate."); } continue; }

                double step = -y / df;
                double cand = x + step;
                double yc = 0.0;
                bool ok = false;
                for (int back = 0; back < 60; ++back) {
                    if (evalSafe(cand, yc)) { ok = true; break; }
                    step *= 0.5;
                    cand = x + step;
                    if (std::abs(step) < 1e-15) break;
                }
                if (!ok) {
                    double root = 0.0;
                    if (bracketRoot(root)) return Value(root);
                    JC2_THROW(MathError, "solve(): f is defined only on a limited interval near the root.");
                }
                x = cand;
                y = yc;
            }
            double root = 0.0;
            if (bracketRoot(root)) return Value(root);
            JC2_THROW(MathError, "Equation solver did not converge.");
        }
    });

    regModuleDefault(math_ns, "solvePoly", {"a", "b", "c", "d", "e"}, 3, [](const std::vector<Value>& args) -> Value {
        std::vector<Complex> roots;
        if (args[2].isUninit()) roots = Complex::solveDegreeOne(args[0].asComplex(), args[1].asComplex());
        else if (args[3].isUninit()) roots = Complex::solveDegreeTwo(args[0].asComplex(), args[1].asComplex(), args[2].asComplex());
        else if (args[4].isUninit()) roots = Complex::solveDegreeThree(args[0].asComplex(), args[1].asComplex(), args[2].asComplex(), args[3].asComplex());
        else roots = Complex::solveDegreeFour(args[0].asComplex(), args[1].asComplex(), args[2].asComplex(), args[3].asComplex(), args[4].asComplex());
        return Value(ComplexMatrix(static_cast<int>(roots.size()), 1, roots));
    });

}

// =================================================================
// [5] 矩阵运算
// =================================================================

}  // namespace jc
