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

static Value makeOdeSolutionFunction(std::shared_ptr<OdeSolution> sol) {
    ObjClosure* cls = GcHeap::get().allocate<ObjClosure>(
        std::vector<std::string>{"t"}, std::vector<bool>{false}, "<ode_solution>", nullptr);
    cls->nativeFn = std::make_any<NativeCallable>([sol](const std::vector<Value>& args) -> Value {
        if (args.size() != 1 ||
            !(args[0].isNumber() || args[0].isBigInt() ||
              args[0].isObjType(ObjType::FRACTION)))
            JC2_THROW(TypeError, "ode solution expects one real numeric argument t.");
        return sol->eval(args[0].asFloat());
    });
    return Value(cls);
}


void BuiltinRegistry::registerCalculus() {

    // 通用 eval 辅助：调用单参数函数 f(x)
    auto evalFunc = [](const Value& f, double x) -> double {
        return safeCallValue(f, { Value(x) }).asFloat();
        };

    regModule(math_ns, "diff", { 2 }, [evalFunc](const std::vector<Value>& args) -> Value {
        Value f = args[0];
        double x = args[1].asFloat();
        double h = 1e-4;
        double d = (-evalFunc(f, x + 2 * h) + 8 * evalFunc(f, x + h)
            - 8 * evalFunc(f, x - h) + evalFunc(f, x - 2 * h)) / (12 * h);
        return Value(d);
        }, {"f", "x0"});

    regModuleDefault(math_ns, "integ", {"f", "a", "b", "n"}, 1, [evalFunc](const std::vector<Value>& args) -> Value {
        Value f = args[0];
        double a = args[1].asFloat(), b = args[2].asFloat();
        int n = !args[3].isUninit() ? static_cast<int>(std::round(args[3].asFloat())) : 100000;
        if (n <= 0 || n % 2 != 0) n = 100000;
        double h = (b - a) / n, s = evalFunc(f, a) + evalFunc(f, b);
        for (int i = 1; i < n; i += 2) { jc::checkInterrupt(); s += 4 * evalFunc(f, a + i * h); }
        for (int i = 2; i < n - 1; i += 2) { jc::checkInterrupt(); s += 2 * evalFunc(f, a + i * h); }
        return Value(s * h / 3.0);
        });

    regModuleDefault(math_ns, "limit", {"f", "x0", "dir"}, 1, [evalFunc](const std::vector<Value>& args) -> Value {
        Value f = args[0];
        double x0 = args[1].asFloat();
        double h = 1e-7;

        auto safeEval = [&](double x) -> double {
            try { return evalFunc(f, x); }
            catch (const jc::EngineInterruptError&) { throw; }
            catch (...) { return std::numeric_limits<double>::quiet_NaN(); }
        };

        std::string dir = "";
        if (!args[2].isUninit()) {
            if (args[2].isString()) dir = args[2].asString();
            else if (args[2].isNumber()) {
                double d = args[2].asFloat();
                dir = d > 0 ? "+" : (d < 0 ? "-" : "");
            }
        }

        if (dir == "+") {
            double v = safeEval(x0 + h);
            if (std::isnan(v)) JC2_THROW(MathError, "Right limit does not exist.");
            return Value(v);
        }
        if (dir == "-") {
            double v = safeEval(x0 - h);
            if (std::isnan(v)) JC2_THROW(MathError, "Left limit does not exist.");
            return Value(v);
        }

        double left = safeEval(x0 - h);
        double right = safeEval(x0 + h);

        if (!std::isnan(left) && !std::isnan(right) && std::abs(left - right) < 1e-4) {
            return Value((left + right) / 2.0);
        }

        JC2_THROW(MathError, "Limit does not exist (left and right limits differ significantly or are undefined).");
        });

    reg("table", {}, [](const std::vector<Value>& args) -> Value {
        // ★ 统一调用约定：args = [f, rest_list]
        if (args.size() < 2) JC2_THROW(RuntimeError, "table() expects at least 2 arguments.");
        Value f = args[0];
        const std::vector<Value>& items = static_cast<ObjList*>(args[1].asObj())->vec;
        int k = callableParamCount(f);

        auto evalRow = [&](const std::vector<Value>& rowArgs,
            std::vector<double>& res_d, std::vector<Complex>& res_c, bool& hasComplex) {
                jc::checkInterrupt();
                Value y_val = safeCallValue(f, rowArgs);
                if (!hasComplex) {
                    try { res_d.push_back(y_val.asFloat()); }
                    catch (...) { hasComplex = true; for (double d : res_d) res_c.push_back(Complex(d)); res_c.push_back(y_val.asComplex()); }
                }
                else { res_c.push_back(y_val.asComplex()); }
            };

        if (items.size() == 3 && k == 1 &&
            !items[0].isObjType(ObjType::REAL_MATRIX) &&
            !items[0].isObjType(ObjType::COMPLEX_MATRIX)) {
            double start = items[0].asFloat(), step = items[1].asFloat();
            int count = static_cast<int>(std::round(items[2].asFloat()));
            if (count <= 0) JC2_THROW(MathError, "count must be positive.");
            std::vector<double> rd; std::vector<Complex> rc; bool hc = false;
            for (int i = 0; i < count; ++i) evalRow({ Value(start + i * step) }, rd, rc, hc);
            if (hc) return Value(ComplexMatrix(count, 1, rc));
            return Value(RealMatrix(count, 1, rd));
        }
        if (items.size() == 1) {
            int N = 0; std::vector<double> rd; std::vector<Complex> rc; bool hc = false;
            if (items[0].isObjType(ObjType::REAL_MATRIX)) {
                const auto& M = static_cast<ObjRealMatrix*>(items[0].asObj())->mat;
                if (M.getCols() != k) JC2_THROW(MathError, "Matrix columns must match function parameter count.");
                N = M.getRows();
                for (int i = 0; i < N; ++i) { std::vector<Value> row; for (int j = 0; j < k; ++j) row.push_back(Value(M(i, j))); evalRow(row, rd, rc, hc); }
            }
            else if (items[0].isObjType(ObjType::COMPLEX_MATRIX)) {
                const auto& M = static_cast<ObjComplexMatrix*>(items[0].asObj())->mat;
                if (M.getCols() != k) JC2_THROW(MathError, "Matrix columns must match function parameter count.");
                N = M.getRows();
                for (int i = 0; i < N; ++i) { std::vector<Value> row; for (int j = 0; j < k; ++j) row.push_back(Value(M(i, j))); evalRow(row, rd, rc, hc); }
            }
            else JC2_THROW(TypeError, "Expected a matrix.");
            if (N == 0) return Value(RealMatrix(0, 0));
            if (hc) return Value(ComplexMatrix(N, 1, rc));
            return Value(RealMatrix(N, 1, rd));
        }
        if (items.size() == static_cast<size_t>(k)) {
            int N = -1;
            for (int i = 0; i < k; ++i) {
                if (items[i].isObjType(ObjType::REAL_MATRIX)) { if (static_cast<ObjRealMatrix*>(items[i].asObj())->mat.getCols() != 1) JC2_THROW(MathError, "Arguments must be column vectors."); if (N == -1) N = static_cast<ObjRealMatrix*>(items[i].asObj())->mat.getRows(); else if (N != static_cast<ObjRealMatrix*>(items[i].asObj())->mat.getRows()) JC2_THROW(MathError, "Vectors must have same length."); }
                else if (items[i].isObjType(ObjType::COMPLEX_MATRIX)) { if (static_cast<ObjComplexMatrix*>(items[i].asObj())->mat.getCols() != 1) JC2_THROW(MathError, "Arguments must be column vectors."); if (N == -1) N = static_cast<ObjComplexMatrix*>(items[i].asObj())->mat.getRows(); else if (N != static_cast<ObjComplexMatrix*>(items[i].asObj())->mat.getRows()) JC2_THROW(MathError, "Vectors must have same length."); }
                else JC2_THROW(TypeError, "Expected column vectors.");
            }
            if (N <= 0) return Value(RealMatrix(0, 0));
            std::vector<double> rd; std::vector<Complex> rc; bool hc = false;
            for (int r = 0; r < N; ++r) { std::vector<Value> row; for (int c = 0; c < k; ++c) { if (items[c].isObjType(ObjType::REAL_MATRIX)) row.push_back(Value(static_cast<ObjRealMatrix*>(items[c].asObj())->mat(r, 0))); else row.push_back(Value(static_cast<ObjComplexMatrix*>(items[c].asObj())->mat(r, 0))); } evalRow(row, rd, rc, hc); }
            if (hc) return Value(ComplexMatrix(N, 1, rc));
            return Value(RealMatrix(N, 1, rd));
        }
        JC2_THROW(RuntimeError, "Argument count mismatch.");
        }, {"f"}, "args");

    // ---- 数值常微分方程：math.ode(f, t0, y0, t1, [options]) ----
    regModuleDefault(math_ns, "ode", {"f", "t0", "y0", "t1", "options"}, 1, [](const std::vector<Value>& args) -> Value {
        Value f = args[0];
        if (!callableAcceptsArgCount(f, 2))
            JC2_THROW(TypeError, "ode() expects f(t, y) with two parameters.");
        if (!args[1].isNumber() || !args[3].isNumber())
            JC2_THROW(TypeError, "ode() t0 and t1 must be numbers.");

        const double t0 = args[1].asFloat();
        double t1 = args[3].asFloat();
        bool scalar = false;
        std::vector<double> y;
        if (args[2].isNumber()) {
            scalar = true;
            y.push_back(args[2].asFloat());
        } else if (args[2].isObjType(ObjType::REAL_MATRIX)) {
            const auto& m = static_cast<ObjRealMatrix*>(args[2].asObj())->mat;
            if (m.getCols() != 1)
                JC2_THROW(MathError, "ode() y0 matrix must be a column vector.");
            for (int i = 0; i < m.getRows(); ++i) y.push_back(m(i, 0));
            if (y.empty()) JC2_THROW(MathError, "ode() y0 cannot be empty.");
        } else {
            JC2_THROW(TypeError, "ode() y0 must be a number or a real column vector.");
        }
        const int dim = static_cast<int>(y.size());

        double h = (t1 - t0) / 100.0;
        double rtol = 1e-8, atol = 1e-10;
        int maxSteps = 100000;
        std::string method = "rk45";
        bool dense = false;
        if (!args[4].isUninit()) {
            if (!args[4].isObjType(ObjType::DICT))
                JC2_THROW(TypeError, "ode() options must be a dict.");
            static const std::set<std::string> allowed = {
                "h", "rtol", "atol", "maxSteps", "method", "dense"
            };
            for (const auto& [k, v] : static_cast<ObjDict*>(args[4].asObj())->entries()) {
                if (!k.isString() || !allowed.count(k.asString()))
                    JC2_THROW(TypeError, "Unknown ode option: '" + k.toRepr() + "'");
            }
            Value v = helpDictGet(args[4], "h");
            if (!v.isNone()) h = v.asFloat();
            v = helpDictGet(args[4], "rtol");
            if (!v.isNone()) rtol = v.asFloat();
            v = helpDictGet(args[4], "atol");
            if (!v.isNone()) atol = v.asFloat();
            v = helpDictGet(args[4], "maxSteps");
            if (!v.isNone()) maxSteps = static_cast<int>(std::round(v.asFloat()));
            v = helpDictGet(args[4], "method");
            if (!v.isNone()) {
                if (!v.isString()) JC2_THROW(TypeError, "ode() method must be a string.");
                method = v.asString();
            }
            v = helpDictGet(args[4], "dense");
            if (!v.isNone()) {
                if (!v.isBool()) JC2_THROW(TypeError, "ode() dense must be a bool.");
                dense = v.asBool();
            }
        }
        if (h == 0.0) JC2_THROW(MathError, "ode() step h cannot be zero.");
        if (rtol <= 0.0 || atol < 0.0) JC2_THROW(MathError, "ode() tolerances must be positive.");
        if (maxSteps <= 0) JC2_THROW(MathError, "ode() maxSteps must be positive.");
        if (method != "rk45" && method != "rk4")
            JC2_THROW(ValueError, "ode() method must be 'rk45' or 'rk4'.");

        const double dir = (t1 >= t0) ? 1.0 : -1.0;

        auto callDeriv = [&](double t, const std::vector<double>& state) -> std::vector<double> {
            Value yv = scalar ? Value(state[0]) : Value(RealMatrix(dim, 1, state));
            GcValueGuard yGuard(yv);
            Value out = safeCallValue(f, { Value(t), yv });
            GcValueGuard outGuard(out);
            if (scalar) {
                if (!out.isNumber())
                    JC2_THROW(TypeError, "ode() f must return a number for a scalar state.");
                return { out.asFloat() };
            }
            if (!out.isObjType(ObjType::REAL_MATRIX))
                JC2_THROW(TypeError, "ode() f must return a real column vector.");
            const auto& m = static_cast<ObjRealMatrix*>(out.asObj())->mat;
            if (m.getCols() != 1 || m.getRows() != dim)
                JC2_THROW(MathError, "ode() f returned a state with the wrong shape.");
            std::vector<double> r(dim);
            for (int i = 0; i < dim; ++i) r[i] = m(i, 0);
            return r;
        };

        auto addScaled = [&](const std::vector<double>& base, double ht,
                             std::initializer_list<std::pair<double, const std::vector<double>*>> terms) {
            std::vector<double> out = base;
            for (const auto& [c, k] : terms) {
                for (int i = 0; i < dim; ++i) out[i] += ht * c * (*k)[i];
            }
            return out;
        };

        std::vector<std::vector<double>> trail;
        std::vector<std::vector<double>> ders;
        auto record = [&](double t, const std::vector<double>& yy) {
            std::vector<double> row;
            row.reserve(1 + dim);
            row.push_back(t);
            for (double v : yy) row.push_back(v);
            trail.push_back(std::move(row));
        };
        record(t0, y);

        if (method == "rk4") {
            double H = std::abs(h);
            if (H <= 0.0) H = std::abs(t1 - t0) / 100.0;
            int steps = static_cast<int>(std::ceil(std::abs(t1 - t0) / H));
            if (steps < 1) steps = 1;
            H = (t1 - t0) / steps;
            double t = t0;
            if (dense) ders.push_back(callDeriv(t0, y));
            for (int s = 0; s < steps; ++s) {
                jc::checkInterrupt();
                auto k1 = callDeriv(t, y);
                auto k2 = callDeriv(t + H / 2.0, addScaled(y, H / 2.0, { {1.0, &k1} }));
                auto k3 = callDeriv(t + H / 2.0, addScaled(y, H / 2.0, { {1.0, &k2} }));
                auto k4 = callDeriv(t + H, addScaled(y, H, { {1.0, &k3} }));
                for (int i = 0; i < dim; ++i)
                    y[i] += H / 6.0 * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]);
                t += H;
                record(t, y);
                if (dense) ders.push_back(callDeriv(t, y));
            }
        } else {
            // Dormand–Prince 5(4)
            const double c2 = 1.0 / 5.0, c3 = 3.0 / 10.0, c4 = 4.0 / 5.0, c5 = 8.0 / 9.0;
            const double a21 = 1.0 / 5.0;
            const double a31 = 3.0 / 40.0, a32 = 9.0 / 40.0;
            const double a41 = 44.0 / 45.0, a42 = -56.0 / 15.0, a43 = 32.0 / 9.0;
            const double a51 = 19372.0 / 6561.0, a52 = -25360.0 / 2187.0,
                         a53 = 64448.0 / 6561.0, a54 = -212.0 / 729.0;
            const double a61 = 9017.0 / 3168.0, a62 = -355.0 / 33.0,
                         a63 = 46732.0 / 5247.0, a64 = 49.0 / 176.0, a65 = -5103.0 / 18656.0;
            const double b1 = 35.0 / 384.0, b3 = 500.0 / 1113.0, b4 = 125.0 / 192.0,
                         b5 = -2187.0 / 6784.0, b6 = 11.0 / 84.0;
            const double d1 = 5179.0 / 57600.0, d3 = 7571.0 / 16695.0, d4 = 393.0 / 640.0,
                         d5 = -92097.0 / 339200.0, d6 = 187.0 / 2100.0, d7 = 1.0 / 40.0;

            double t = t0;
            h = dir * std::abs(h);
            int steps = 0;
            while (dir * (t1 - t) > 1e-14) {
                if (++steps > maxSteps)
                    JC2_THROW(MathError, "ode() exceeded maxSteps; the system may be stiff.");
                jc::checkInterrupt();
                if (dir * (t + h - t1) > 0.0) h = t1 - t;

                auto k1 = callDeriv(t, y);
                auto k2 = callDeriv(t + c2 * h, addScaled(y, h, { {a21, &k1} }));
                auto k3 = callDeriv(t + c3 * h, addScaled(y, h, { {a31, &k1}, {a32, &k2} }));
                auto k4 = callDeriv(t + c4 * h, addScaled(y, h, { {a41, &k1}, {a42, &k2}, {a43, &k3} }));
                auto k5 = callDeriv(t + c5 * h, addScaled(y, h, { {a51, &k1}, {a52, &k2}, {a53, &k3}, {a54, &k4} }));
                auto k6 = callDeriv(t + h, addScaled(y, h, { {a61, &k1}, {a62, &k2}, {a63, &k3}, {a64, &k4}, {a65, &k5} }));
                std::vector<double> y5 = addScaled(y, h, {
                    {b1, &k1}, {b3, &k3}, {b4, &k4}, {b5, &k5}, {b6, &k6}
                });
                auto k7 = callDeriv(t + h, y5);

                double err2 = 0.0;
                for (int i = 0; i < dim; ++i) {
                    double y4 = y[i] + h * (d1 * k1[i] + d3 * k3[i] + d4 * k4[i]
                        + d5 * k5[i] + d6 * k6[i] + d7 * k7[i]);
                    double scale = atol + rtol * std::max(std::abs(y[i]), std::abs(y5[i]));
                    double e = (y5[i] - y4) / (scale == 0.0 ? 1e-300 : scale);
                    err2 += e * e;
                }
                double err = std::sqrt(err2 / dim);
                if (err <= 1.0 || std::abs(h) <= 1e-14 * (1.0 + std::abs(t))) {
                    if (dense && ders.empty()) ders.push_back(k1);
                    t += h;
                    y = y5;
                    record(t, y);
                    if (dense) ders.push_back(k7);
                    double factor = (err == 0.0) ? 5.0 : std::min(5.0, std::max(0.2, 0.9 * std::pow(err, -0.2)));
                    h *= factor;
                } else {
                    h *= std::max(0.1, 0.9 * std::pow(err, -0.2));
                }
            }
        }

        if (dense) {
            auto sol = std::make_shared<OdeSolution>();
            sol->dim = dim;
            sol->scalar = scalar;
            sol->hermite = true;
            for (const auto& row : trail) {
                sol->t.push_back(row[0]);
                sol->y.emplace_back(row.begin() + 1, row.end());
            }
            sol->d = ders;
            return makeOdeSolutionFunction(sol);
        }

        const int rows = static_cast<int>(trail.size());
        const int cols = 1 + dim;
        std::vector<double> flat;
        flat.reserve(static_cast<size_t>(rows) * cols);
        // Matrix 底层是列主序：按列填充，行 = 时间点，列 = t, y1...
        for (int c = 0; c < cols; ++c) {
            for (int r = 0; r < rows; ++r) flat.push_back(trail[r][c]);
        }
        return Value(RealMatrix(rows, cols, flat));
        });

    regModuleDefault(math_ns, "odeInterp", {"solution", "method", "f"}, 2, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isObjType(ObjType::REAL_MATRIX))
            JC2_THROW(TypeError, "odeInterp() expects a real matrix from math.ode().");
        const auto& m = static_cast<ObjRealMatrix*>(args[0].asObj())->mat;
        if (m.getRows() < 1 || m.getCols() < 2)
            JC2_THROW(MathError, "odeInterp() expects a matrix with t and at least one state column.");

        std::string method = "linear";
        if (!args[1].isUninit()) {
            if (!args[1].isString()) JC2_THROW(TypeError, "odeInterp() method must be a string.");
            method = args[1].asString();
        }
        if (method != "linear" && method != "hermite")
            JC2_THROW(ValueError, "odeInterp() method must be 'linear' or 'hermite'.");

        const int rows = m.getRows();
        const int dim = m.getCols() - 1;
        auto sol = std::make_shared<OdeSolution>();
        sol->dim = dim;
        sol->scalar = (dim == 1);
        sol->hermite = (method == "hermite");
        for (int r = 0; r < rows; ++r) {
            sol->t.push_back(m(r, 0));
            std::vector<double> state(dim);
            for (int c = 0; c < dim; ++c) state[c] = m(r, 1 + c);
            sol->y.push_back(std::move(state));
        }
        for (int r = 1; r < rows; ++r) {
            if ((sol->t[1] > sol->t[0]) ? !(sol->t[r] > sol->t[r - 1])
                                        : !(sol->t[r] < sol->t[r - 1]))
                JC2_THROW(MathError, "odeInterp() time column must be monotonic.");
        }

        sol->d.assign(rows, std::vector<double>(dim, 0.0));
        if (sol->hermite) {
            const bool hasF = !args[2].isUninit() && !args[2].isNone();
            if (hasF) {
                Value f = args[2];
                if (!callableAcceptsArgCount(f, 2))
                    JC2_THROW(TypeError, "odeInterp() f(t, y) must take two parameters.");
                for (int r = 0; r < rows; ++r) {
                    Value yv = sol->scalar ? Value(sol->y[r][0]) : Value(RealMatrix(dim, 1, sol->y[r]));
                    GcValueGuard yGuard(yv);
                    Value out = safeCallValue(f, { Value(sol->t[r]), yv });
                    GcValueGuard outGuard(out);
                    if (sol->scalar) {
                        if (!out.isNumber()) JC2_THROW(TypeError, "odeInterp() f must return a number for a scalar state.");
                        sol->d[r][0] = out.asFloat();
                    } else {
                        if (!out.isObjType(ObjType::REAL_MATRIX))
                            JC2_THROW(TypeError, "odeInterp() f must return a real column vector.");
                        const auto& fm = static_cast<ObjRealMatrix*>(out.asObj())->mat;
                        if (fm.getCols() != 1 || fm.getRows() != dim)
                            JC2_THROW(MathError, "odeInterp() f returned a state with the wrong shape.");
                        for (int c = 0; c < dim; ++c) sol->d[r][c] = fm(c, 0);
                    }
                }
            } else if (rows >= 2) {
                for (int r = 0; r < rows; ++r) {
                    int a = (r == 0) ? 0 : r - 1;
                    int b = (r == rows - 1) ? rows - 1 : r + 1;
                    double h = sol->t[b] - sol->t[a];
                    for (int c = 0; c < dim; ++c) sol->d[r][c] = (sol->y[b][c] - sol->y[a][c]) / h;
                }
            }
        }
        return makeOdeSolutionFunction(sol);
        });
}

// =================================================================
// [Phase 2] 错误处理 (pcall, isError, assert)
// =================================================================

void BuiltinRegistry::registerCAS() {
    auto* fnsPtr = &builtins;

    auto toBigInt = [](const Value& v) -> BigInt {
        return v.isBigInt() ? v.asBigInt() : BigInt(static_cast<int64_t>(std::round(v.asFloat())));
    };

    auto getVarName = [](const Value& v, const std::string& funcName) -> std::string {
        if (v.isString()) return v.asString();
        if (v.isSymbolic() && v.asSymbolic().ptr->getType() == SymType::VAR) return static_cast<SymVar*>(v.asSymbolic().ptr)->name;
        JC2_THROW(TypeError, "" + funcName + "() expects a variable name (string or symbol).");
    };

    reg("sym", { 1 }, [getVarName](const std::vector<Value>& args) -> Value {
        // ★ 数值通道：sym(1) → 符号的 1（SymNum）。
        //   用途是给"精确数值"一条进入符号域的入口：数学函数的符号捕获判据是
        //   "参数是否 Symbolic"（见 regMath），而 exact 数值（int/float/BigInt/
        //   Fraction/Complex）本身不是 Symbolic，于是 exp(1) 只能走数值分支掉成浮点。
        //   有了这个通道，exp(sym(1)) 保持 exp(1)，与 exp(cas.e()) 同路。
        const Value& v = args[0];
        // 已经是符号值就原样返回（幂等）：sym(sym(1)) == sym(1)、sym(cas.i()) 可用。
        // sym() 的定位是"确保拿到符号值"，对符号输入报错没有道理。
        // 注意 sym("x") 仍走变量通道（字符串代表变量名），不受影响。
        if (v.isSymbolic()) return v;
        if (v.isInt32() || v.isFloat() || v.isBigInt() || v.isObjType(ObjType::FRACTION) || v.isComplex()) {
            // SymExpr 由 CASVal（值语义）构造，不保留原 Value 的引用；
            // Value(SymExpr) 现在一律包装为 ObjSym，所以结果是符号的。
            // 复数经 SymExpr(const Complex&) 产出 real + imag*i
            // （imag == 0 退化为实数，real == 0 退化为 imag*i）。
            return Value(v.asSymbolic());
        }
        std::string name = getVarName(args[0], "sym");
        if (name.empty()) JC2_THROW(ValueError, "sym() variable name cannot be empty.");

        return Value(SymExpr::makeVar(name));
        }, {"name"});

    reg("symbolics", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (!args[0].isString()) JC2_THROW(TypeError, "symbolics() expects a string.");
        std::string s = args[0].asString();
        std::vector<SymExpr> syms;
        std::istringstream iss(s);
        std::string token;
        while (iss >> token) {
            syms.push_back(SymExpr::makeVar(token));
        }
        if (syms.empty()) return Value(SymMatrix(1, 0));
        return Value(SymMatrix(1, static_cast<int>(syms.size()), syms));
        }, {"names"});

    // ★ 符号常量工厂：cas.pi() / cas.e() / cas.i() 返回**符号**常量节点。
    //   数值形式是 math.pi() / math.e()；符号场景走这三个入口。
    //   常量是独立的 SymType::CONST 节点，不是普通变量，所以不会被同名用户符号冒充。
    regModule(cas_ns, "pi", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(SymExpr::makeConst(SymConstId::Pi));
        }, {});
    regModule(cas_ns, "e", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(SymExpr::makeConst(SymConstId::E));
        }, {});
    regModule(cas_ns, "i", { 0 }, [](const std::vector<Value>&) -> Value {
        return Value(SymExpr::makeConst(SymConstId::I));
        }, {});

    regModule(cas_ns, "RootOf", { 3 }, [getVarName](const std::vector<Value>& args) -> Value {
        SymExpr poly = args[0].asSymbolic();
        std::string var = getVarName(args[1], "RootOf");
        SymExpr k = args[2].asSymbolic();
        return Value(SymExpr::makeFunc("RootOf", std::vector<SymNode*>{
            poly.ptr, SymExpr::makeVar(var).ptr, k.ptr
        }));
        }, {"poly", "var", "k"});

    regModule(cas_ns, "RootSum", { 3 }, [getVarName](const std::vector<Value>& args) -> Value {
        SymExpr expr = args[0].asSymbolic();
        std::string var = getVarName(args[1], "RootSum");
        SymExpr poly = args[2].asSymbolic();
        return Value(SymExpr::makeFunc("RootSum", std::vector<SymNode*>{
            expr.ptr, SymExpr::makeVar(var).ptr, poly.ptr
        }));
        }, {"expr", "var", "poly"});

    regModule(cas_ns, "expand", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.expand());
        return Value(expand(args[0].asSymbolic()));
        }, {"expr"});

    regModule(cas_ns, "simplify", { 1 }, [](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.simplify());
        return Value(full_simplify(args[0].asSymbolic()));
        }, {"expr"});

    regModule(cas_ns, "contract", { 1 }, [](const std::vector<Value>& args) -> Value {
        return Value(contract(args[0].asSymbolic()));
        }, {"expr"});

    regModule(cas_ns, "trigsimp", { 1 }, [](const std::vector<Value>& args) -> Value {
        return Value(trigsimp(args[0].asSymbolic()));
        }, {"expr"});

    auto makeArityMap = []() {
        std::map<std::string, std::set<int>> result;
        if (!VM::activeVM) return result;
        for (const auto& [name, params] : VM::activeVM->getBuiltinParamNames()) {
            int maxA = static_cast<int>(params.size());
            int def = 0;
            auto it = VM::activeVM->getBuiltinDefaultCount().find(name);
            if (it != VM::activeVM->getBuiltinDefaultCount().end()) def = it->second;
            for (int i = maxA - def; i <= maxA; ++i) result[name].insert(i);
        }
        return result;
    };
    auto doEvalf = [fnsPtr, this, makeArityMap](const SymExpr& inputExpr) -> Value {
        SymExpr expr = evalFloat(inputExpr);
        expr = collapseSymFuncs(expr, *fnsPtr, makeArityMap());
        if (isConstantExpr(expr)) {
            try {
                std::map<std::string, Value> emptyEnv;
                auto arities = makeArityMap();
                SymbolicFuncResolver resolver = [fnsPtr, arities](const std::string& name, const std::vector<Value>& fnArgs) -> Value {
                    auto it = fnsPtr->find(name);
                    if (it != fnsPtr->end()) {
                        auto ait = arities.find(name);
                        if (ait != arities.end() && !ait->second.empty()) {
                            if (ait->second.find(static_cast<int>(fnArgs.size())) == ait->second.end()) {
                                JC2_THROW(RuntimeError, "Function '" + name + "' expects wrong number of arguments.");
                            }
                        }
                        return it->second(fnArgs);
                    }
                    JC2_THROW(RuntimeError, "Function '" + name + "' not found");
                };
                return evalUniversal(expr.ptr, emptyEnv, resolver);
            } catch (const jc::EngineInterruptError&) {
                throw;
            } catch (...) {}
        }
        return Value(expr);
    };

    regModule(cas_ns, "subs", { 3 }, [fnsPtr, this, makeArityMap](const std::vector<Value>& args) -> Value {
        SymExpr result;
        SymMatrix matResult;
        bool isMat = args[0].isObjType(ObjType::SYM_MATRIX);
        if (isMat) matResult = static_cast<ObjSymMatrix*>(args[0].asObj())->mat;
        else result = args[0].asSymbolic();

        std::vector<std::string> vars;
        std::vector<SymExpr> vals;

        if (args[1].isString()) {
            vars.push_back(args[1].asString());
        }
        else if (args[1].isSymbolic() && args[1].asSymbolic().ptr->getType() == SymType::VAR) {
            vars.push_back(static_cast<SymVar*>(args[1].asSymbolic().ptr)->name);
        }
        else if (args[1].isObjType(ObjType::LIST)) {
            const auto& lst = static_cast<ObjList*>(args[1].asObj())->vec;
            for (size_t i = 0; i < lst.size(); ++i) {
                Value v = lst[i];
                if (v.isString()) {
                    vars.push_back(v.asString());
                } else if (v.isSymbolic() && v.asSymbolic().ptr->getType() == SymType::VAR) {
                    vars.push_back(static_cast<SymVar*>(v.asSymbolic().ptr)->name);
                } else {
                    JC2_THROW(TypeError, "subs() variable list must contain strings or symbols.");
                }
            }
        }
        else {
            JC2_THROW(TypeError, "subs() second argument must be a string, symbol, or list.");
        }

        if (vars.size() == 1) {
            vals.push_back(args[2].asSymbolic());
        }
        else if (args[2].isObjType(ObjType::REAL_MATRIX)) {
            const auto& rm = static_cast<ObjRealMatrix*>(args[2].asObj())->mat;
            for (int i = 0; i < rm.getRows(); ++i)
                for (int j = 0; j < rm.getCols(); ++j)
                    vals.push_back(SymExpr(rm(i, j)));
        }
        else if (args[2].isObjType(ObjType::COMPLEX_MATRIX)) {
            const auto& cm = static_cast<ObjComplexMatrix*>(args[2].asObj())->mat;
            for (int i = 0; i < cm.getRows(); ++i)
                for (int j = 0; j < cm.getCols(); ++j)
                    vals.push_back(SymExpr(cm(i, j)));
        }
        else if (args[2].isObjType(ObjType::LIST)) {
            const auto& lst = static_cast<ObjList*>(args[2].asObj())->vec;
            for (size_t i = 0; i < lst.size(); ++i) {
                Value v = lst[i];
                vals.push_back(v.asSymbolic());
            }
        }
        else {
            JC2_THROW(TypeError, "subs() third argument must be a value, matrix, or list.");
        }

        if (vars.size() != vals.size())
            JC2_THROW(TypeError, "subs() variable count (" + std::to_string(vars.size()) +
                ") and value count (" + std::to_string(vals.size()) + ") must match.");

        if (isMat) {
            for (size_t i = 0; i < vars.size(); ++i)
                matResult = matResult.subs(vars[i], vals[i]);
            return Value(matResult);
        } else {
            for (size_t i = 0; i < vars.size(); ++i)
                result = subs(result, vars[i], vals[i]);

            result = simplify(collapseSymFuncs(result, *fnsPtr, makeArityMap()));

            // ★ 不再在此把 SymNum 降级为原生数值。
            //   符号族出口（diff / simplify / factor / limit …）一律走 Value(符号结果)，
            //   纯常数保持符号是本模块的统一语义；只有这里曾额外降级，导致
            //   cas.subs(x, x, 5) 给出 int 5，而 cas.diff(x,x) 给出符号 1 —— 同族不一致。
            //   （跨类型相等已在 Value::equals 里补齐，== 1 仍为 true。）
            return Value(result);
        }
        }, {"expr", "var", "val"});

    regModule(cas_ns, "toFunc", { 2 }, [this](const std::vector<Value>& args) -> Value {
        jc::SymExpr ast = args[0].asSymbolic();
        std::vector<std::string> varNames;
        if (args[1].isObjType(ObjType::LIST)) {
            for (const auto& v : static_cast<ObjList*>(args[1].asObj())->vec) {
                if (v.isString()) {
                    varNames.push_back(v.asString());
                } else if (v.isSymbolic() && v.asSymbolic().ptr->getType() == SymType::VAR) {
                    varNames.push_back(static_cast<SymVar*>(v.asSymbolic().ptr)->name);
                } else {
                    JC2_THROW(RuntimeError, "Variable names must be strings or symbols.");
                }
            }
        }
        else if (args[1].isString()) {
            varNames.push_back(args[1].asString());
        }
        else if (args[1].isSymbolic() && args[1].asSymbolic().ptr->getType() == SymType::VAR) {
            varNames.push_back(static_cast<SymVar*>(args[1].asSymbolic().ptr)->name);
        }
        else {
            JC2_THROW(TypeError, "toFunc(): 2nd argument must be a string, symbol, or List of variable names.");
        }
        if (!jc::VM::activeVM) JC2_THROW(RuntimeError, "toFunc(): VM context lost.");
        return jc::compileSymbolicFunction(*jc::VM::activeVM, ast, varNames);
        }, {"expr", "vars"});

    regModule(cas_ns, "evalf", { 1 }, [doEvalf](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.evalFloat());
        return doEvalf(args[0].asSymbolic());
        }, {"expr"});

    // Numeric converters use this internal hook instead of resolving a global
    // named "evalf". The evaluator returns a native number for constant
    // expressions, and leaves the symbolic value unchanged when free variables
    // prevent numeric evaluation.
    if (VM::activeVM) {
        VM::activeVM->setSymbolicNumericEvaluator(
            [doEvalf](const Value& value) -> Value {
                if (!value.isSymbolic()) return value;
                return doEvalf(value.asSymbolic());
            });
    }

    regModule(cas_ns, "evalv", { 1 }, [fnsPtr, this, makeArityMap](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::SYM_MATRIX)) return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.evalValue());
        SymExpr expr = args[0].asSymbolic();
        expr = evalValue(expr);
        expr = simplify(collapseSymFuncs(expr, *fnsPtr, makeArityMap()));

        if (isConstantExpr(expr)) {
            try {
                std::map<std::string, Value> emptyEnv;
                auto arities = makeArityMap();
                SymbolicFuncResolver resolver = [fnsPtr, arities](const std::string& name, const std::vector<Value>& fnArgs) -> Value {
                    auto it = fnsPtr->find(name);
                    if (it != fnsPtr->end()) {
                        auto ait = arities.find(name);
                        if (ait != arities.end() && !ait->second.empty()) {
                            if (ait->second.find(static_cast<int>(fnArgs.size())) == ait->second.end()) {
                                JC2_THROW(RuntimeError, "Function '" + name + "' expects wrong number of arguments.");
                            }
                        }
                        return it->second(fnArgs);
                    }
                    JC2_THROW(RuntimeError, "Function '" + name + "' not found");
                };
                return evalUniversal(expr.ptr, emptyEnv, resolver);
            } catch (const jc::EngineInterruptError&) {
                throw;
            } catch (...) {}
        }
        return Value(expr);
        }, {"expr"});

    regModule(cas_ns, "replaceRule", { 3 }, [](const std::vector<Value>& args) -> Value {
        SymExpr expr = args[0].asSymbolic();
        SymExpr pattern = args[1].asSymbolic();
        SymExpr target = args[2].asSymbolic();
        return Value(jc::simplify(jc::applyRule(expr, pattern, target)));
    }, {"expr", "pat", "tgt"});

    regModule(cas_ns, "solve", { 2 }, [getVarName](const std::vector<Value>& args) -> Value {
        auto roots = jc::solveEq(args[0].asSymbolic(), getVarName(args[1], "solve"));
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (const auto& r : roots) {
            if (r.ptr->getType() == SymType::FUNC) {
                auto func = static_cast<SymFunc*>(r.ptr);
                if (func->name == "RootOf" && func->args.size() == 3) {
                    SymExpr P(func->args[0]);
                    std::string dummy = static_cast<SymVar*>(func->args[1])->name;
                    int k = 1;
                    if (func->args[2]->getType() == SymType::NUM) {
                        auto [isInt, val] = jc::extractExactInt(static_cast<SymNum*>(func->args[2])->value);
                        if (isInt) k = static_cast<int>(val);
                    }

                    auto coeffs = jc::extractCoeffs(P, dummy);
                    int deg = static_cast<int>(coeffs.size()) - 1;
                    // ★ 只把 1~3 次的 RootOf 展开成根式。4 次的 Ferrari 展开会爆炸
                    //   （Φ_5 = x^4+x^3+x^2+x+1 曾输出几十行嵌套根式），
                    //   保留 RootOf 更紧凑且同样精确、可数值化。
                    if (deg >= 1 && deg <= 3) {
                        auto exactRoots = jc::getExactRoots(coeffs);
                        if (!exactRoots.empty() && k >= 1 && k <= deg) {
                            L->vec.push_back(Value(exactRoots[k - 1]));
                            continue;
                        }
                    }
                }
            }
            L->vec.push_back(Value(r));
        }
        return Value(L);
    }, {"expr", "var"});

    regModule(cas_ns, "polyDiv", { 3 }, [getVarName](const std::vector<Value>& args) -> Value {
        auto [q, r] = jc::polyDiv(args[0].asSymbolic(), args[1].asSymbolic(), getVarName(args[2], "polyDiv"));
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        L->vec.push_back(Value(q));
        L->vec.push_back(Value(r));
        L->is_frozen = true;
        L->is_hashable_cached = true;
        return Value(L);
    }, {"A", "B", "var"});

    regModule(cas_ns, "polyGCD", { 3 }, [getVarName](const std::vector<Value>& args) -> Value {
        return Value(jc::polyGCD(args[0].asSymbolic(), args[1].asSymbolic(), getVarName(args[2], "polyGCD")));
    }, {"A", "B", "var"});

    regModule(cas_ns, "resultant", { 3 }, [getVarName](const std::vector<Value>& args) -> Value {
        return Value(jc::polyResultant(args[0].asSymbolic(), args[1].asSymbolic(), getVarName(args[2], "resultant")));
    }, {"A", "B", "var"});

    regModule(cas_ns, "factor", { 1 }, [](const std::vector<Value>& args) -> Value {
        return Value(jc::factor(args[0].asSymbolic()));
        }, {"expr"});

    regModule(cas_ns, "factorReal", { 1 }, [](const std::vector<Value>& args) -> Value {
        return Value(jc::factorReal(args[0].asSymbolic()));
        }, {"expr"});

    regModuleDefault(cas_ns, "taylor", {"expr", "var", "a", "order"}, 1, [getVarName](const std::vector<Value>& args) -> Value {
        int order = !args[3].isUninit() ? static_cast<int>(std::round(args[3].asFloat())) : 5;
        return Value(jc::taylor(args[0].asSymbolic(), getVarName(args[1], "taylor"), args[2].asSymbolic(), order));
    });

    regModuleDefault(cas_ns, "limit", {"expr", "var", "val", "dir"}, 1, [getVarName](const std::vector<Value>& args) -> Value {
        std::string dir = "";
        if (!args[3].isUninit()) {
            if (!args[3].isString()) JC2_THROW(TypeError, "Symbolic limit direction must be a string ('+' or '-').");
            dir = args[3].asString();
        }
        SymExpr valExpr;
        if (args[2].isString()) valExpr = SymExpr::makeVar(args[2].asString());
        else valExpr = args[2].asSymbolic();

        if (args[0].isObjType(ObjType::SYM_MATRIX)) {
            return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.limit(getVarName(args[1], "limit"), valExpr, dir).simplify());
        }
        return Value(jc::limit(args[0].asSymbolic(), getVarName(args[1], "limit"), valExpr, dir));
    });

    // ── 原函数残差的复数测试点检查：返回 (可求值点数, 通过数) ──
    // verifyInteg 与 integ 出口自检共用，避免两套判据。
    // 复数测试点可避开实数域的定义域陷阱（log(-x)、sqrt(-x)）；模长取小以免高次幂放大误差。
    auto residualCheckCounts = [doEvalf](const SymExpr& residualIn) -> std::pair<int, int> {
        SymExpr residual = jc::simplify(residualIn);
        if (residual.isZero()) return { 1, 1 };   // 残差恒零：等价于"全部通过"

        std::set<std::string> vars;
        jc::collectAllVars(residual.ptr, vars);

        static const std::vector<Complex> test_vals = {
            Complex(0.271828, 0.314159),
            Complex(0.141421, -0.173205),
            Complex(-0.223606, 0.264575),
            Complex(0.331662, 0.316227),
            Complex(-0.123456, -0.654321)
        };

        int valid_tests = 0;
        int pass_count = 0;
        for (const auto& tv : test_vals) {
            SymExpr subbed = residual;
            for (const auto& v : vars) {
                if (v != "i" && v != "I" && v != "PI" && v != "E") {
                    subbed = jc::subs(subbed, v, SymExpr(tv));
                }
            }
            try {
                Value res = doEvalf(subbed);
                if (res.isSymbolic()) continue; // 数值化不彻底，跳过该测试点
                valid_tests++;
                double err = res.isComplex() ? res.asComplex().modulus() : std::abs(res.asFloat());
                if (err < 1e-4) pass_count++;
            } catch (const jc::EngineInterruptError&) {
                throw;
            } catch (...) {}
        }
        return { valid_tests, pass_count };
    };

    // 是否存在确凿反证：至少一个可求值的测试点上残差不可忽略。
    // 只在 true 时拒绝，因此"一个点都求不出"不会误杀本来正确的解。
    auto antiderivativeInvalid = [residualCheckCounts](const SymExpr& f, const SymExpr& F, const std::string& var) -> bool {
        auto counts = residualCheckCounts(jc::diff(F, var) - f);
        return counts.first > 0 && counts.second < counts.first;
    };

    regModule(cas_ns, "verifyInteg", { 2 }, [getVarName, doEvalf, residualCheckCounts](const std::vector<Value>& args) -> Value {
        SymExpr expr = args[0].asSymbolic();
        std::string var = getVarName(args[1], "verifyInteg");
        SymExpr integral = jc::integrate(expr, var);
        auto counts = residualCheckCounts(jc::diff(integral, var) - expr);
        return Value(counts.first > 0 && counts.second == counts.first);
    }, {"expr", "var"});

    regModule(cas_ns, "diff", { 2 }, [getVarName](const std::vector<Value>& args) -> Value {
        if (args[0].isObjType(ObjType::SYM_MATRIX)) {
            std::string var = getVarName(args[1], "diff");
            return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.diff(var).simplify());
        }
        SymExpr expr = args[0].asSymbolic();
        std::string var = getVarName(args[1], "diff");
        // 出口用 full_simplify —— 也就是 cas.simplify 的那套规范形。用户拿到的东西
        // 必须满足 simplify(diff(e)) == diff(e)，否则下游之间按结构做的去重/缓存就
        // 建立在不一致的表示上（实测 diff(exp(x)/x) 给出 exp(x)*x^(-1) - exp(x)*x^(-2)，
        // 规范形是 exp(x)*(x-1)*x^(-2)）。
        // 只在最外层加：diff/integrate 内部的递归仍用轻量 simplify —— 那里上重型
        // 多重宇宙会在 Cardano 嵌套根式上失控（见 Symbolic.cpp 中 solve 那段注释）。
        return Value(full_simplify(jc::diff(expr, var)));
        }, {"expr", "var"});

    regModuleDefault(cas_ns, "integ", {"expr", "var", "a", "b"}, 2, [getVarName, antiderivativeInvalid](const std::vector<Value>& args) -> Value {
        if (args[2].isUninit() != args[3].isUninit()) JC2_THROW(TypeError, "integ() requires both bounds or neither.");
        if (args[0].isObjType(ObjType::SYM_MATRIX)) {
            std::string var = getVarName(args[1], "integ");
            if (!args[2].isUninit() && !args[3].isUninit()) {
                SymExpr a = args[2].asSymbolic();
                SymExpr b = args[3].asSymbolic();
                SymMatrix res = static_cast<ObjSymMatrix*>(args[0].asObj())->mat.integ(var);
                return Value((res.subs(var, b) - res.subs(var, a)).simplify());
            }
            return Value(static_cast<ObjSymMatrix*>(args[0].asObj())->mat.integ(var).simplify());
        }
        SymExpr expr = args[0].asSymbolic();
        std::string var = getVarName(args[1], "integ");

        if (args[2].isUninit() != args[3].isUninit()) JC2_THROW(TypeError, "integ() requires both bounds or neither.");
        if (!args[2].isUninit()) {
            SymExpr a = args[2].asSymbolic();
            SymExpr b = args[3].asSymbolic();
            return Value(jc::defint(expr, var, a, b));
        }
        // 同 diff：出口用 full_simplify 归一成 cas.simplify 的规范形。
        // 实测 integ(x*log(x)) 原本给出 1/2*x^2*log(x) - 1/4*x^2，规范形是
        // x^2*(1/2*log(x) - 1/4) —— 后者把公共因子提了出来，更紧凑。
        SymExpr result = full_simplify(jc::integrate(expr, var));
        // ★ 出口自检：换元类策略靠纯语法回代还原变量，内层若给出复对数形式的原函数，
        //   回代后 √(负数) 的开方分支选择可能让结果整体翻号（实测
        //   integ(p^2/sqrt(1-p^2)) 返回的原函数导数为 -f）。
        //   推导过程中的策略级自检拦不住的（求值器较弱）由这里兜底：
        //   宁可不给答案，也不能给错答案。
        if (antiderivativeInvalid(expr, result, var)) {
            JC2_THROW(CalculusError, "The generated antiderivative failed verification.");
        }
        return Value(result);
        });

    // ── 符号假设：分支感知化简的前提 ──
    // 假设按变量名存在独立的 thread_local 环境里（不挂节点，理由见 Symbolic.h）。
    // 作用域全局，与 SymConfig 一致；必须能显式清空，否则陈旧假设会污染后续计算。
    regModuleDefault(cas_ns, "assume", {"var", "tag"}, 1, [getVarName](const std::vector<Value>& args) -> Value {
        std::string var = getVarName(args[0], "assume");
        if (args[1].isUninit()) {           // 只给变量：清除该变量的假设
            jc::SymAssume::clear(var);
            return Value::none();
        }
        if (!args[1].isString()) {
            JC2_THROW(TypeError, "assume() expects a tag string.");
        }
        jc::Assumption a;
        std::string tag = args[1].asString();
        if (!jc::SymAssume::parseTag(tag, a)) {
            JC2_THROW(ValueError, "assume() unknown tag '" + tag + "'. Expected positive, negative, real, or nonzero.");
        }
        jc::SymAssume::set(var, a);
        return Value::none();
    });

    regModule(cas_ns, "assumptions", { 0 }, [](const std::vector<Value>&) -> Value {
        ObjDict* d = GcHeap::get().allocate<ObjDict>();
        GcObjGuard guard(d);
        for (const auto& kv : SymAssume::list()) {
            Value key(kv.first);
            d->set(key, Value(std::string(SymAssume::tagName(kv.second))));
        }
        return Value(d);
    }, {});

    regModule(cas_ns, "clearAssumptions", { 0 }, [](const std::vector<Value>&) -> Value {
        jc::SymAssume::clearAll();
        return Value::none();
    }, {});
}


}  // namespace jc
