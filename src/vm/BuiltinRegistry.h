#ifndef JC2_BUILTIN_REGISTRY_H
#define JC2_BUILTIN_REGISTRY_H

#include "../memory/Value.h"
#include "../frontend/Utf8.h"
#include "../memory/Exceptions.h"
#include "VmException.h"
#include <any>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace jc {

using NativeCallable = std::function<Value(const std::vector<Value>&)>;

// ═══════════════════════════════════════════
// 共享工具函数（BuiltinRegistry + Evaluator 通用）
// ═══════════════════════════════════════════
namespace helpers {

    inline ObjDict* getDictMap(const Value& v, const std::string& fnName) {
        if (v.isObjType(ObjType::DICT)) return static_cast<ObjDict*>(v.asObj());
        JC2_THROW(TypeError, "" + fnName + "() expects a Dict.");
    }

    inline bool isTruthy(const Value& v) {
        return v.truthy();
    }

    inline std::vector<double> extractDS(const Value& v, const std::string& f) {
        if (v.isObjType(ObjType::REAL_MATRIX))
            return static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData();
        if (v.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto cd = static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData();
            std::vector<double> r(cd.size());
            for (size_t i = 0; i < cd.size(); ++i) {
                if (std::abs(cd[i].imag) > 1e-15)
                    JC2_THROW(TypeError, f + "() requires real data.");
                r[i] = cd[i].real;
            }
            return r;
        }
        if (v.isObjType(ObjType::LIST)) {
            const auto& vec = static_cast<ObjList*>(v.asObj())->vec;
            std::vector<double> r(vec.size());
            for (size_t i = 0; i < vec.size(); ++i) {
                r[i] = vec[i].asFloat();
            }
            return r;
        }
        JC2_THROW(TypeError, f + "() requires a matrix/vector or list.");
    }

    inline double computeMean(const std::vector<double>& d) {
        double s = 0; for (double v : d) s += v; return s / d.size();
    }
    inline double computeVar(const std::vector<double>& d) {
        double s = 0, sq = 0;
        for (double v : d) { s += v; sq += v * v; }
        double m = s / d.size();
        return sq / d.size() - m * m;
    }
    inline double computeStd(const std::vector<double>& d) { return std::sqrt(computeVar(d)); }
    inline double computeSvar(const std::vector<double>& d) {
        return computeVar(d) * static_cast<double>(d.size()) / static_cast<double>(d.size() - 1);
    }
    inline double computeCov(const std::vector<double>& X, const std::vector<double>& Y) {
        double mX = computeMean(X), mY = computeMean(Y);
        double c = 0;
        for (size_t i = 0; i < X.size(); ++i) c += (X[i] - mX) * (Y[i] - mY);
        return c / X.size();
    }
    inline double computeCorr(const std::vector<double>& X, const std::vector<double>& Y) {
        return computeCov(X, Y) / (computeStd(X) * computeStd(Y));
    }

    inline std::vector<double> toVecHelper(const Value& v, const std::string& fn) {
        if (v.isObjType(ObjType::REAL_MATRIX))
            return static_cast<ObjRealMatrix*>(v.asObj())->mat.rawData();
        if (v.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto cd = static_cast<ObjComplexMatrix*>(v.asObj())->mat.rawData();
            std::vector<double> r(cd.size());
            for (size_t i = 0; i < cd.size(); ++i) {
                if (!Tol::isEq(cd[i].imag, 0.0))
                    JC2_THROW(TypeError, fn + "() requires real data.");
                r[i] = cd[i].real;
            }
            return r;
        }
        JC2_THROW(TypeError, fn + "() expects a matrix/vector.");
    }

    inline Value toRowVec(const std::vector<double>& v) {
        int n = static_cast<int>(v.size());
        if (n == 0) return Value(RealMatrix(1, 0));
        return Value(RealMatrix(1, n, v));
    }

    inline Value callClosure(ObjClosure* cl,
        const std::vector<Value>& args) {
        if (!cl || !cl->isNative())
            JC2_THROW(RuntimeError, "Closure is not callable in this context.");
        auto& fn = std::any_cast<NativeCallable&>(cl->nativeFn);
        return fn(args);
    }

    // ═══ Phase 2 回调 ═══
    // 通用闭包调用器（Evaluator 注入带作用域管理的版本，VM 走 nativeFn）
    inline std::function<Value(ObjClosure*,
        const std::vector<Value>&)> callFunctionCallback = nullptr;
    // 路径解析器（相对路径 → 绝对路径）
    inline std::function<std::string(const std::string&)> resolvePathCallback = nullptr;
    // 安全调用闭包：优先用回调，降级到 nativeFn
    inline Value safeCallFunction(ObjClosure* cl,
        const std::vector<Value>& args) {
        if (callFunctionCallback) return callFunctionCallback(cl, args);
        return callClosure(cl, args);  // 降级到 nativeFn 直调
    }
    // 安全调用任意可调用值（函数/类型/类/带 __call__ 的实例）：优先用回调，降级到闭包直调
    inline std::function<Value(const Value&, const std::vector<Value>&)> callValueCallback = nullptr;
    inline Value safeCallValue(const Value& callee,
        const std::vector<Value>& args) {
        if (callValueCallback) return callValueCallback(callee, args);
        if (callee.isFunctionClosure()) return callClosure(callee.asFunction(), args);
        JC2_THROW(RuntimeError, "Value is not callable.");
    }
    // 判断可调用值是否接受指定参数个数（函数按 closure 判定；可调用类型按 converterArity；类/__call__ 实例宽松放行）
    inline bool callableAcceptsArgCount(const Value& callee, int n) {
        if (callee.isFunctionClosure()) return callee.asFunction()->acceptsArgCount(n);
        if (callee.isType()) {
            ObjTypeDef* td = static_cast<ObjTypeDef*>(callee.asObj());
            if (td->converterArity.empty()) return true;
            return td->converterArity.count(n) > 0;
        }
        return true;
    }
    // 判断一个值是否可调用（函数/可调用类型/类/带 __call__ 的实例）
    inline bool isCallableValue(const Value& callee) {
        if (callee.isFunctionClosure()) return true;
        if (callee.isType()) return static_cast<ObjTypeDef*>(callee.asObj())->converter ? true : false;
        if (callee.isClass()) return true;
        if (callee.isInstance()) {
            auto c = callee.asInstance()->classDef;
            while (c) { if (c->members.count("__call__") || c->properties.count("__call__")) return true; c = c->parent; }
        }
        return false;
    }
    // 推断可调用值的参数个数（table() 用：函数看 paramNames/arity，可调用类型看 converterParamNames/Arity）
    inline int callableParamCount(const Value& callee) {
        if (callee.isFunctionClosure()) {
            ObjClosure* cl = callee.asFunction();
            int k = static_cast<int>(cl->paramNames.size());
            if (k == 0 && cl->isNative()) { k = cl->maxArgs(); if (k == 0) k = 1; }
            return k;
        }
        if (callee.isType()) {
            ObjTypeDef* td = static_cast<ObjTypeDef*>(callee.asObj());
            if (!td->converterParamNames.empty()) {
                return static_cast<int>(td->converterParamNames.size());
            }
            if (td->converterArity.empty()) return 1;
            return *td->converterArity.rbegin();
        }
        return 1;
    }
    // 安全路径解析：优先用回调，降级到当前目录拼接
    inline std::string safeResolvePath(const std::string& path) {
        if (resolvePathCallback) return resolvePathCallback(path);
        namespace fs = std::filesystem;
        fs::path p(reinterpret_cast<const char8_t*>(path.c_str()));
        if (p.is_absolute()) {
            auto u8str = p.u8string();
            return std::string(u8str.begin(), u8str.end());
        }
        auto u8str = fs::weakly_canonical(fs::current_path() / p).u8string();
        return std::string(u8str.begin(), u8str.end());
    }

    // ═══ Dunder 调用机制（VM/Evaluator 通过回调注入 self 绑定）═══
    // 静态回调：由 VM 或 Evaluator 在初始化时设置，用于绑定 self
    inline std::function<void(const std::string&, const Value&)> setGlobalCallback = nullptr;
    inline std::function<Value(const std::string&)> getGlobalCallback = nullptr;
    // 检查 Instance 是否有指定 dunder 方法：只在类域解析（模板表 + static 域，沿继承链），
    // 与 §2.1 的"dunder 例外"一致——实例袋子里的影子不算
    inline bool hasDunder(const Value& val, const std::string& name) {
        if (!val.isInstance()) return false;
        auto c = val.asInstance()->classDef;
        while (c) {
            if (c->members.count(name) || c->properties.count(name)) return true;
            c = c->parent;
        }
        return false;
    }

    // ★ 展开成位置参数（list/set/matrix/string + 带 __unpack__ 的实例）
    //   返回 false 表示不是可展开类型（由调用方报错）
    inline bool spreadPositional(const Value& iterable, std::vector<Value>& out) {
        if (iterable.isObjType(ObjType::LIST)) {
            for (auto& e : static_cast<ObjList*>(iterable.asObj())->vec) out.push_back(e);
            return true;
        }
        if (iterable.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(iterable.asObj())->entries()) out.push_back(e);
            return true;
        }
        if (iterable.isObjType(ObjType::REAL_MATRIX)) {
            auto& m = static_cast<ObjRealMatrix*>(iterable.asObj())->mat;
            for (int c = 0; c < m.getCols(); ++c) out.push_back(Value(m.getCol(c)));
            return true;
        }
        if (iterable.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto& m = static_cast<ObjComplexMatrix*>(iterable.asObj())->mat;
            for (int c = 0; c < m.getCols(); ++c) out.push_back(Value(m.getCol(c)));
            return true;
        }
        if (iterable.isString()) {
            ObjString* objStr = iterable.asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char ch : str) out.push_back(Value(std::string(1, ch)));
            } else {
                size_t len = objStr->charLength;
                for (size_t ci = 0; ci < len; ++ci) out.push_back(Value(utf8::substring(str, ci, 1, false)));
            }
            return true;
        }
        if (iterable.isInstance() && hasDunder(iterable, "__unpack__")) {
            auto [found, unpacked] = invokeDunder(iterable.asInstance(), "__unpack__");
            if (found) {
                GcValueGuard guard(unpacked);
                if (!unpacked.isObjType(ObjType::LIST)) JC2_THROW(TypeError, "__unpack__() must return a list.");
                for (auto& e : static_cast<ObjList*>(unpacked.asObj())->vec) out.push_back(e);
                return true;
            }
        }
        return false;
    }
    // ==============================================================
    // ★ Native 上下文栈：供 C++ 内建原生态环境使用
    // ==============================================================
    inline std::vector<Value> nativeSelfStack;
    inline std::vector<Value> nativeClassStack;

    inline std::pair<bool, Value> tryCallDunder(
        ObjInstance* inst,
        const char* methodName,
        const std::vector<Value>& args = {})
    {
        auto c = inst->classDef;
        std::string sname(methodName);
        while (c) {
            auto it = c->properties.find(sname);
            if (it != c->properties.end() && it->second.val.isFunctionClosure()) {
                // ★ 启用原生无污染栈压入环境 (避开污染 globals! )
                nativeSelfStack.push_back(Value(inst));
                nativeClassStack.push_back(Value(c));
                Value result;
                try {
                    result = safeCallFunction(it->second.val.asFunction(), args);
                }
                catch (...) {
                    nativeSelfStack.pop_back(); nativeClassStack.pop_back();
                    throw;
                }
                nativeSelfStack.pop_back(); nativeClassStack.pop_back();
                return { true, result };
            }
            c = c->parent;
        }
        return { false, Value::none() };
    }

    inline std::function<Value(const std::string&)> evalCallback = nullptr;
    // ★ 可注入的 runFile 回调（导入脚本使用）
    inline std::function<void(const std::string&)> runFileCallback = nullptr;
    inline std::vector<std::string> g_scriptDirStack;

    // 供 import 使用：相对路径先相对“当前正在执行的模块目录”，
    // 再回退到 cwd / exe / modules / lib；绝对路径不搜索。
    inline std::string safeResolveImportPath(const std::string& path) {
        namespace fs = std::filesystem;
        auto toU8Path = [](const std::string& s) {
            return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
        };
        auto toU8String = [](const fs::path& p) {
            auto u = p.u8string();
            return std::string(u.begin(), u.end());
        };
        fs::path p = toU8Path(path);
        if (p.is_absolute()) return toU8String(p);
        if (!g_scriptDirStack.empty() && !g_scriptDirStack.back().empty()) {
            fs::path candidate = toU8Path(g_scriptDirStack.back()) / p;
            std::error_code ec;
            if (fs::exists(candidate, ec)) return toU8String(candidate);
        }
        return safeResolvePath(path);
    }

    // ★ 边界：本辅助同步执行实例的 __iter__/__next__，无法挂起。
    //   语言入口若接受任意可迭代值（如 toArray），必须走可恢复操作（见 VM::makeToArrayOperation）；
    //   其余调用点的接收者都是原生 list/set/string/matrix，不会进入实例分支。
    template<typename Func>
    inline bool iterateIterable(const Value& iterable, Func callback) {
        if (iterable.isInstance() && hasDunder(iterable, "__iter__")) {
            auto inst = iterable.asInstance();
            auto [hasIter, iterObj] = invokeDunder(inst, "__iter__");
            if (hasIter) {
                GcValueGuard guard(iterObj);
                auto iterInst = iterObj.asInstance();
                if (iterInst->c_nativeNext) {
                    while (true) {
                        Value nextVal = iterInst->c_nativeNext(iterInst);
                        if (nextVal.isUninit()) break;
                        if (!callback(nextVal)) break;
                    }
                } else {
                    while (true) {
                        // ★ `__next__` 抛 StopIteration = 迭代到头（§2.1.1 / documentation.json）。
                        //   只裹这一次调用，回调（循环体）在 try 之外。
                        bool exhausted = false;
                        Value nextVal;
                        try {
                            auto [hasNext, got] = invokeDunder(iterInst, "__next__");
                            if (!hasNext) break;
                            nextVal = got;
                        } catch (const ValueException& e) {
                            if (!(e.val.isInstance() && err::StopIterationClass &&
                                  e.val.asInstance()->classDef->conformsTo(err::StopIterationClass))) throw;
                            exhausted = true;
                        } catch (const Jc2Error& e) {
                            if (!(err::StopIterationClass && e.errorClass == err::StopIterationClass)) throw;
                            exhausted = true;
                        }
                        if (exhausted) break;
                        if (!callback(nextVal)) break;
                    }
                }
                return true;
            }
        }
        // ★ 字符串：按 code point 迭代，元素是长度 1 的字符串。
        //   与 for-in / spreadPositional / charAt 同一套语义（非 ASCII 用 utf8::substring 切）。
        //   放在这里让所有依赖 iterateIterable 的内建（map/filter/reduce/any/all/countIf/
        //   groupBy/indexOf/count/join…）一次性获得字符串支持。
        if (iterable.isString()) {
            ObjString* objStr = iterable.asObjString();
            const std::string& str = objStr->str;
            if (objStr->isAscii) {
                for (char ch : str) {
                    if (!callback(Value(std::string(1, ch)))) break;
                }
            } else {
                size_t len = objStr->charLength;
                for (size_t ci = 0; ci < len; ++ci) {
                    if (!callback(Value(utf8::substring(str, ci, 1, false)))) break;
                }
            }
            return true;
        }
        return false;
    }

// ═══════════════════════════════════════════
// 值比较引擎 (Value Comparison)
// ═══════════════════════════════════════════
    inline bool checkEqual(const Value& lhs, const Value& rhs) {
        if (lhs.isNumber() && rhs.isNumber()) return Tol::isEq(lhs.asNumber(), rhs.asNumber());
        if (lhs.isComplex() && rhs.isComplex()) {
            Complex a = lhs.asComplex(), b = rhs.asComplex();
            return Tol::isEq(a.real, b.real) && Tol::isEq(a.imag, b.imag);
        }
        return Value::equals(lhs, rhs);
    }

    inline bool checkLess(const Value& lhs, const Value& rhs) {
        if (lhs.isString() && rhs.isString())
            return lhs.asString() < rhs.asString();

        if (lhs.isString() || rhs.isString())
            JC2_THROW(TypeError, "Cannot compare string with non-string type.");

        if (lhs.isBigInt() && rhs.isBigInt())
            return lhs.asBigInt() < rhs.asBigInt();

        if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::FRACTION))
            return static_cast<ObjFraction*>(lhs.asObj())->frac < static_cast<ObjFraction*>(rhs.asObj())->frac;

        if ((lhs.isBigInt() && rhs.isObjType(ObjType::FRACTION)) ||
            (lhs.isObjType(ObjType::FRACTION) && rhs.isBigInt())) {
            Fraction a = lhs.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(lhs.asObj())->frac : Fraction(lhs.asBigInt());
            Fraction b = rhs.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(rhs.asObj())->frac : Fraction(rhs.asBigInt());
            return a < b;
        }

        // ★ 新增：符号表达式不支持数值大小比较
        if (lhs.isSymbolic() || rhs.isSymbolic())
            JC2_THROW(TypeError, "Cannot compare symbolic expressions with '<' or '>'.");

        double a = lhs.asFloat(), b = rhs.asFloat();
        return (a < b && !Tol::isEq(a, b));
    }

    inline bool checkGreater(const Value& lhs, const Value& rhs) {
        return checkLess(rhs, lhs);
    }
} // namespace helpers

// ═══════════════════════════════════════════
// TypeSig — 函数类型签名（参数/返回类型，「或」集合）
// ═══════════════════════════════════════════
struct TypeSig {
    std::vector<std::variant<BuiltinType, std::string>> types;  // 空 = 无约束(any)
    int sameAsParam = -1;  // >=0: 返回类型 = 第 N 个参数的类型
    TypeSig() = default;
    static TypeSig bt(BuiltinType t) { TypeSig s; s.types.push_back(t); return s; }
    static TypeSig cls(const std::string& n) { TypeSig s; s.types.push_back(n); return s; }
    static TypeSig sameAs(int n) { TypeSig s; s.sameAsParam = n; return s; }
    static TypeSig of(std::vector<std::variant<BuiltinType, std::string>> t) { TypeSig s; s.types = std::move(t); return s; }
};

// ═══════════════════════════════════════════
// BuiltinRegistry — 纯无状态函数注册表
// ═══════════════════════════════════════════
class BuiltinRegistry {
public:
    void registerAll();

    std::map<std::string, NativeCallable>& getBuiltins() { return builtins; }
    std::map<std::string, std::vector<std::string>>& getParamNames() { return builtinParamNames; }
    std::map<std::string, std::string>& getRestName() { return builtinRestName; }
    std::map<std::string, std::vector<std::string>>& getKwargNames() { return builtinKwargNames; }
    std::map<std::string, std::string>& getKwargsName() { return builtinKwargsName; }
    std::map<std::string, int>& getKwargDefaultCount() { return builtinKwargDefaultCount; }
    std::map<std::string, std::vector<std::string>>& getKwargDefaultValueTexts() { return builtinKwargDefaultValueTexts; }
    const std::map<std::string, NativeCallable>& getBuiltins() const { return builtins; }
    const std::map<std::string, std::vector<std::string>>& getParamNames() const { return builtinParamNames; }
    const std::map<std::string, std::string>& getRestName() const { return builtinRestName; }
    const std::map<std::string, std::vector<std::string>>& getKwargNames() const { return builtinKwargNames; }
    const std::map<std::string, std::string>& getKwargsName() const { return builtinKwargsName; }
    const std::map<std::string, int>& getKwargDefaultCount() const { return builtinKwargDefaultCount; }
    const std::map<std::string, std::vector<std::string>>& getKwargDefaultValueTexts() const { return builtinKwargDefaultValueTexts; }
    std::map<std::string, std::vector<TypeSig>>& getParamTypes() { return builtinParamTypes; }
    std::map<std::string, TypeSig>& getReturnType() { return builtinReturnType; }
    const std::map<std::string, std::vector<TypeSig>>& getParamTypes() const { return builtinParamTypes; }
    const std::map<std::string, TypeSig>& getReturnType() const { return builtinReturnType; }
    const std::map<std::string, int>& getDefaultCount() const { return builtinDefaultCount; }

private:
    std::map<std::string, NativeCallable> builtins;
    std::map<std::string, std::vector<std::string>> builtinParamNames;
    std::map<std::string, std::string> builtinRestName;
    std::map<std::string, std::vector<std::string>> builtinKwargNames;
    std::map<std::string, std::string> builtinKwargsName;
    std::map<std::string, int> builtinKwargDefaultCount;
    std::map<std::string, std::vector<std::string>> builtinKwargDefaultValueTexts;
    std::map<std::string, std::vector<TypeSig>> builtinParamTypes;
    std::map<std::string, TypeSig> builtinReturnType;
    std::map<std::string, int> builtinDefaultCount;

    void regFixed(const std::string& name, std::vector<std::string> paramNames, int defaultCount, NativeCallable fn,
        std::string restName, std::vector<std::string> kwargNames, std::string kwargsName, int kwargDefaultCount,
        std::vector<std::string> kwargDefaultValueTexts, std::vector<TypeSig> paramTypes, TypeSig returnType) {
        builtins[name] = std::move(fn);
        builtinDefaultCount[name] = defaultCount;
        builtinParamNames[name] = std::move(paramNames);
        builtinRestName[name] = std::move(restName);
        builtinKwargNames[name] = std::move(kwargNames);
        builtinKwargsName[name] = std::move(kwargsName);
        builtinKwargDefaultCount[name] = kwargDefaultCount;
        builtinKwargDefaultValueTexts[name] = std::move(kwargDefaultValueTexts);
        builtinParamTypes[name] = std::move(paramTypes);
        builtinReturnType[name] = std::move(returnType);
    }

    void reg(const std::string& name, std::set<int> arity, NativeCallable fn,
        std::vector<std::string> paramNames = {}, std::string restName = "",
        std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0,
        std::vector<std::string> kwargDefaultValueTexts = {},
        std::vector<TypeSig> paramTypes = {}, TypeSig returnType = TypeSig()) {
        int minA = 0, maxA = 0;
        if (!arity.empty()) { minA = *arity.begin(); maxA = *arity.rbegin(); }
        if (maxA > 0) {
            for (int i = static_cast<int>(paramNames.size()); i < maxA; ++i)
                paramNames.push_back("_" + std::to_string(i));
        }
        regFixed(name, std::move(paramNames), maxA - minA, std::move(fn), std::move(restName),
            std::move(kwargNames), std::move(kwargsName), kwargDefaultCount,
            std::move(kwargDefaultValueTexts), std::move(paramTypes), std::move(returnType));
    }

    void regDefault(const std::string& name, std::vector<std::string> paramNames, int defaultCount, NativeCallable fn,
        std::string restName = "",
        std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0,
        std::vector<std::string> kwargDefaultValueTexts = {},
        std::vector<TypeSig> paramTypes = {}, TypeSig returnType = TypeSig()) {
        builtinDefaultCount[name] = defaultCount;
        std::set<int> arity;
        int minA = static_cast<int>(paramNames.size()) - defaultCount;
        for (int a = minA; a <= static_cast<int>(paramNames.size()); ++a) arity.insert(a);
        reg(name, std::move(arity), std::move(fn), std::move(paramNames), std::move(restName),
            std::move(kwargNames), std::move(kwargsName), kwargDefaultCount,
            std::move(kwargDefaultValueTexts), std::move(paramTypes), std::move(returnType));
    }

    // ★ 数学常量（math.PI / math.E / math.i / math.I）：初始化与 sys.resetConst 共用
    void populateMathConstants();

    void registerMath();
    void registerComplex();
    void registerFraction();
    void registerPolySolver();
    void registerMatrixOps();
    void registerDecompositions();
    void registerLinearSolvers();
    void registerVectors();
    void registerNumberTheory();
    void registerStatistics();
    void registerRandom();
    void registerSystemUtils();
    void registerControlFlow();
    void registerStringFunctions();
    void registerArrayFunctions();
    void registerDictFunctions();
    void registerListConversion();
    void registerIntrospection();
    void registerFormatType();
    void registerHigherOrder();
    void registerCalculus();        // ★ Phase 2
    void registerCAS();             // ★ CAS
    void registerErrorHandling();   // ★ Phase 2
    void registerSystemShell();
    void registerTypeChecks();
    void registerSetFunctions();

    ObjNamespace* sys_ns = nullptr;
    ObjNamespace* cas_ns = nullptr;
    ObjNamespace* math_ns = nullptr;
    ObjNamespace* random_ns = nullptr;
    ObjNamespace* ast_ns = nullptr;

    ObjClosure* regModule(ObjNamespace* ns, const std::string& name, std::set<int> arity, NativeCallable fn, std::vector<std::string> paramNames = {}, std::string restName = "", std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0, std::vector<std::string> kwargDefaultValueTexts = {}, std::vector<TypeSig> paramTypes = {}, TypeSig returnType = TypeSig());
    void regModuleDefault(ObjNamespace* ns, const std::string& name, std::vector<std::string> paramNames, int defaultCount, NativeCallable fn, std::string restName = "", std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0, std::vector<std::string> kwargDefaultValueTexts = {}, std::vector<TypeSig> paramTypes = {}, TypeSig returnType = TypeSig());
    ObjClosure* regMethod(ObjClass* proto, const std::string& name, std::vector<std::string> paramNames, NativeCallable fn, int defaultCount = 0, std::string restName = "", std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0, std::vector<std::string> kwargDefaultValueTexts = {}, std::vector<TypeSig> paramTypes = {}, TypeSig returnType = TypeSig());
};

void registerPredefinedClasses();

} // namespace jc
#endif // JC2_BUILTIN_REGISTRY_H
