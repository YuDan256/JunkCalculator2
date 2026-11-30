#ifndef JC2_VM_INTERNAL_BUILTIN_PRELUDE_H
#define JC2_VM_INTERNAL_BUILTIN_PRELUDE_H

#include "vm/BuiltinRegistry.h"
#include "vm/VM.h"
#include "vm/HelpRouter.h"
#include "vm/internal/PathUtils.h"
#include "memory/GcHeap.h"
#include "vm/EngineInterrupt.h"
#include "memory/Exceptions.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace jc {

// ---- 帮助注册 API 的参数校验辅助 ----
inline std::string helpPathArg(const Value& v) {
    if (!v.isString()) JC2_THROW(TypeError, "Help path must be a string.");
    std::string p = v.asString();
    if (!HelpRouter::isValidPath(p)) JC2_THROW(TypeError, "Invalid help path: '" + p + "'");
    return p;
}

inline Value helpDictGet(const Value& d, const std::string& key) {
    if (!d.isObjType(ObjType::DICT)) return Value::none();
    for (const auto& [k, v] : static_cast<ObjDict*>(d.asObj())->entries()) {
        if (k.isString() && k.asString() == key) return v;
    }
    return Value::none();
}

inline std::string helpStringArg(const Value& v, const char* what) {
    if (!v.isString()) JC2_THROW(TypeError, std::string(what) + " must be a string.");
    return v.asString();
}

inline std::vector<std::string> helpStringList(const Value& v, const char* what) {
    std::vector<std::string> out;
    if (v.isNone()) return out;
    if (v.isString()) { out.push_back(v.asString()); return out; }
    if (v.isObjType(ObjType::LIST)) {
        for (const auto& x : static_cast<ObjList*>(v.asObj())->vec) {
            if (!x.isString()) JC2_THROW(TypeError, std::string(what) + " must be strings.");
            out.push_back(x.asString());
        }
        return out;
    }
    JC2_THROW(TypeError, std::string(what) + " must be a string or list of strings.");
    return out;
}

inline std::string helpDescValue(const Value& v) {
    if (v.isNone()) return "";
    if (v.isString()) return v.asString();
    if (v.isObjType(ObjType::LIST)) {
        std::string out;
        for (const auto& x : static_cast<ObjList*>(v.asObj())->vec) {
            if (!x.isString()) JC2_THROW(TypeError, "desc lines must be strings.");
            if (!out.empty()) out += "\n";
            out += x.asString();
        }
        return out;
    }
    JC2_THROW(TypeError, "desc must be a string or list of strings.");
    return "";
}

// ★ 共用实现（Dict 方法与全局函数唯一真值源）：接收者与错误消息里的名字都作为参数。
//   Dict 方法传调用栈上的 self 与原名（行为逐字不变）；全局 getFields/hasField 传 args[0]/args[1]。
// ★ 类级反射：把一个类（及其祖先）的公开成员名收集起来。
//   实例成员 = members（方法/模板）+ properties 里非 static 的字段声明；
//   静态成员 = properties 里 is_static 的条目；私有成员在 privateMembers，一律不可见。
//   用 std::set 收集，天然去重并按字母序输出——顺序与存储形态无关（槽位 / 溢出表 /
//   从工作区加载回来的类都一样），因此存档前后结果稳定。
inline void collectInstanceMemberNames(ObjClass* cls, std::set<std::string>& out) {
    for (ObjClass* c = cls; c; c = c->parent) {
        for (const auto& [k, pd] : c->members) {
            if (!pd.is_local) out.insert(k);
        }
        for (const auto& [k, pd] : c->properties) {
            if (!pd.is_static && !pd.is_local) out.insert(k);
        }
    }
}
inline void collectStaticMemberNames(ObjClass* cls, std::set<std::string>& out) {
    for (ObjClass* c = cls; c; c = c->parent) {
        for (const auto& [k, pd] : c->properties) {
            if (pd.is_static && !pd.is_local) out.insert(k);
        }
    }
}
inline bool classHasMember(ObjClass* cls, const std::string& name) {
    for (ObjClass* c = cls; c; c = c->parent) {
        if (c->privateMembers.count(name)) return false;   // 私有同名成员对外不可见
        auto mit = c->members.find(name);
        if (mit != c->members.end()) return !mit->second.is_local;
        auto pit = c->properties.find(name);
        if (pit != c->properties.end()) return !pit->second.is_local;
    }
    return false;
}

inline Value fieldsOfValue(const Value& self, const char* what) {
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            for (const auto& [k, v] : ns->fields) L->vec.push_back(Value(k));
            return Value(L);
        }
        if (self.isClass()) {
            auto cls = static_cast<ObjClass*>(self.asObj());
            std::set<std::string> names;
            collectInstanceMemberNames(cls, names);
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            for (const auto& n : names) L->vec.push_back(Value(n));
            return Value(L);
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            // ownForEach 会把类模板上的真实标志带出来（含私有属性的 is_local）。
            std::set<std::string> names;
            inst->ownForEach([&](const std::string& k, const PropertyDescriptor& v) {
                if (!v.is_local) names.insert(k);
            });
            ObjList* L = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(L);
            for (const auto& n : names) L->vec.push_back(Value(n));
            return Value(L);
        }
        if (!self.isObjType(ObjType::DICT)) {
            JC2_THROW(TypeError, std::string(what) + "() expects a Dict, Instance, Namespace, or Class.");
        }
        ObjDict* d = helpers::getDictMap(self, what);
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); L->vec.push_back(k); }
        return Value(L);
}
// ★ getFieldInfo(objOrClass, name)：公开属性的元信息，找不到或私有则返回 none。
//   返回 dict：isMethod（值是不是闭包）/ isStatic / isConst / isAbstract。
//   与 hasField 同一可见性口径：私有属性一律不可见。
inline Value fieldInfoOfValue(const Value& self, const Value& key, const char* what) {
        if (!key.isString()) return Value::none();
        const std::string& name = key.asString();
        auto build = [](const Value& val, bool isStatic, bool isConst, bool isAbstract) -> Value {
            ObjDict* d = GcHeap::get().allocate<ObjDict>();
            GcObjGuard guard(d);
            d->set(Value("isMethod"), Value(val.isFunctionClosure()));
            d->set(Value("isStatic"), Value(isStatic));
            d->set(Value("isConst"), Value(isConst));
            d->set(Value("isAbstract"), Value(isAbstract));
            return Value(d);
        };
        if (self.isClass()) {
            auto cls = static_cast<ObjClass*>(self.asObj());
            for (ObjClass* c = cls; c; c = c->parent) {
                if (c->privateMembers.count(name)) return Value::none();
                auto mit = c->members.find(name);
                if (mit != c->members.end())
                    return build(mit->second.val, false, mit->second.is_const, mit->second.is_abstract);
                auto pit = c->properties.find(name);
                if (pit != c->properties.end())
                    return build(pit->second.val, pit->second.is_static, pit->second.is_const, pit->second.is_abstract);
            }
            return Value::none();
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            if (!inst->ownHas(name)) return Value::none();
            const PropFlags pf = inst->propFlags(name);
            if (pf.is_local) return Value::none();
            const Value* v = inst->ownGet(name);
            return build(v ? *v : Value::none(), pf.is_static, pf.is_const, pf.is_abstract);
        }
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            auto it = ns->fields.find(name);
            if (it == ns->fields.end()) return Value::none();
            return build(*(it->second.upval->location), false, false, false);
        }
        if (self.isObjType(ObjType::DICT)) {
            ObjDict* d = helpers::getDictMap(self, what);
            auto it = d->keyMap.find(key);
            if (it == d->keyMap.end()) return Value::none();
            return build(d->values[it->second], false, false, false);
        }
        JC2_THROW(TypeError, std::string(what) + "() expects a Dict, Instance, Namespace, or Class.");
}
inline Value hasFieldOfValue(const Value& self, const Value& key, const char* what) {
        if (self.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(self.asObj());
            if (!key.isString()) return Value(false);
            return Value(ns->fields.find(key.asString()) != ns->fields.end());
        }
        if (self.isClass()) {
            auto cls = static_cast<ObjClass*>(self.asObj());
            if (!key.isString()) return Value(false);
            return Value(classHasMember(cls, key.asString()));
        }
        if (self.isInstance()) {
            auto inst = self.asInstance();
            if (!key.isString()) return Value(false);
            const PropFlags pf = inst->propFlags(key.asString());
            return Value(inst->ownHas(key.asString()) && !pf.is_local);
        }
        if (!self.isObjType(ObjType::DICT)) {
            JC2_THROW(TypeError, std::string(what) + "() expects a Dict, Instance, Namespace, or Class.");
        }
        ObjDict* d = helpers::getDictMap(self, what);
        return Value(d->keyMap.find(key) != d->keyMap.end());
}
// ★ getStatics(Class)：只列静态成员，字母序。私有静态不可见。
inline Value staticsOfValue(const Value& self, const char* what) {
        if (!self.isClass()) {
            JC2_THROW(TypeError, std::string(what) + "() expects a Class.");
        }
        auto cls = static_cast<ObjClass*>(self.asObj());
        std::set<std::string> names;
        collectStaticMemberNames(cls, names);
        ObjList* L = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(L);
        for (const auto& n : names) L->vec.push_back(Value(n));
        return Value(L);
}

    // 替代 Evaluator 中的路径状态
    inline std::string g_workspacePath = "";
    // 获取当前路径
    inline std::string g_cwd() {
        if (!helpers::g_scriptDirStack.empty()) return helpers::g_scriptDirStack.back();
        auto u8str = std::filesystem::current_path().u8string();
        return std::string(u8str.begin(), u8str.end());
    }

    // =================================================================
    // 跨模块 Dunder 调用桥梁
    // =================================================================
    inline const char* DUNDER_HASH = "__hash__";
    inline const char* DUNDER_ABS = "__abs__";
    inline const char* DUNDER_STR = "__str__";
    inline const char* DUNDER_BOOL = "__bool__";
    inline const char* DUNDER_LEN = "__len__";
    inline const char* DUNDER_ADD = "__add__";
    inline const char* DUNDER_SUB = "__sub__";
    inline const char* DUNDER_MUL = "__mul__";
    inline const char* DUNDER_DIV = "__div__";
    inline const char* DUNDER_LDIV = "__ldiv__";
    inline const char* DUNDER_ITER = "__iter__";
    inline const char* DUNDER_NEXT = "__next__";
    inline const char* DUNDER_CALL = "__call__";
    inline const char* DUNDER_GETITEM = "__getitem__";

    inline std::pair<bool, Value> invokeNativeDunder(ObjInstance* inst, const char* methodName, const std::vector<Value>& args) {
        if (!VM::activeVM) return {false, Value::none()};
        Value self(inst);
        auto [method, owner] = VM::activeVM->findDunder(self, std::string(methodName));
        if (!method || method->isBytecode()) return {false, Value::none()};
        return {true, VM::activeVM->callDunder(self, method, owner, args)};
    }

    inline std::pair<bool, Value> invokeDunder(ObjInstance* inst, const char* methodName, const std::vector<Value>& args) {
        ObjClosure* method = nullptr;
        ObjClass* ownerClass = nullptr;
        ObjClass* c = inst->classDef;
        std::string sname(methodName);
        // ★ dunder 只在类域解析（docs/OOP_MODEL_DESIGN.md §2.1）：先看本类模板，再沿父类链
        while (c) {
            const PropertyDescriptor* pdesc = c->ownMember(sname);
            if (pdesc && !pdesc->is_static && pdesc->val.isFunctionClosure()) {
                method = pdesc->val.asFunction();
                ownerClass = c;
                break;
            }
            c = c->parent;
        }
        if (!method) return {false, Value::none()};

        if (method->isNative() && !method->isBytecode()) {
            helpers::nativeSelfStack.push_back(Value(inst));
            helpers::nativeClassStack.push_back(Value(ownerClass));
            Value result;
            try {
                auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
                result = fn(args);
            }
            catch (...) {
                helpers::nativeSelfStack.pop_back(); helpers::nativeClassStack.pop_back();
                throw;
            }
            helpers::nativeSelfStack.pop_back(); helpers::nativeClassStack.pop_back();
            return {true, result};
        }
        else if (method->isBytecode()) {
            // Native/builtin boundary: this is the one place where C++ code
            // must wait for a script dunder; route it through the same
            // Invocation frame as VM call sites.
            return {true, VM::activeVM->callDunder(Value(inst), method, ownerClass, args)};
        }
        return {false, Value::none()};
    }

    // =================================================================
    // 容器元素键生成器（保证内容相同的 Set/Dict 无论插入顺序如何，都能生成相同的键用于去重）
    // =================================================================

    // =================================================================
// 符号函数坍缩器：递归求值所有参数已为纯数字的 SymFunc 节点
// sin(0) → 0,  cos(PI) → -1,  etc.
// =================================================================
    inline bool isConstantExpr(const SymExpr& expr) {
        if (!expr.ptr) return true;
        switch (expr.ptr->getType()) {
            case SymType::NUM: return true;
            // ★ 常量（pi/e/i）是独立的 CONST 节点，不是名为 "PI"/"E"/"i" 的变量。
            //   这里曾经只认 SymType::VAR 上的那几个名字，于是常量节点被判成
            //   "非常量表达式"，evalf 的数值折叠整条路都对 π 视而不见。
            case SymType::CONST: return true;
            case SymType::VAR: return false;   // 自由变量（sym("PI") 之类也是它）
            case SymType::ADD:
                for (auto& arg : static_cast<SymAdd*>(expr.ptr)->args)
                    if (!isConstantExpr(SymExpr(arg))) return false;
                return true;
            case SymType::MUL:
                for (auto& arg : static_cast<SymMul*>(expr.ptr)->args)
                    if (!isConstantExpr(SymExpr(arg))) return false;
                return true;
            case SymType::POW: {
                auto p = static_cast<SymPow*>(expr.ptr);
                return isConstantExpr(SymExpr(p->base)) && isConstantExpr(SymExpr(p->exp));
            }
            case SymType::FUNC:
                for (auto& arg : static_cast<SymFunc*>(expr.ptr)->args)
                    if (!isConstantExpr(SymExpr(arg))) return false;
                return true;
        }
        return false;
    }

    template<typename MapType, typename ArityMapType>
    inline SymExpr collapseSymFuncs(const SymExpr& expr, const MapType& fns, const ArityMapType& arities) {
        jc::checkInterrupt();
        if (!expr.ptr) return expr;

        switch (expr.ptr->getType()) {
        case SymType::NUM:
        case SymType::VAR:
            return expr;

        case SymType::ADD: {
            auto add = static_cast<SymAdd*>(expr.ptr);
            SymExpr result(BigInt(0));
            for (auto& arg : add->args)
                result = result + collapseSymFuncs(SymExpr(arg), fns, arities);
            return result;
        }

        case SymType::MUL: {
            auto mul = static_cast<SymMul*>(expr.ptr);
            SymExpr result(BigInt(1));
            for (auto& arg : mul->args)
                result = result * collapseSymFuncs(SymExpr(arg), fns, arities);
            return result;
        }

        case SymType::POW: {
            auto pow = static_cast<SymPow*>(expr.ptr);
            return collapseSymFuncs(SymExpr(pow->base), fns, arities) ^
                collapseSymFuncs(SymExpr(pow->exp), fns, arities);
        }

        case SymType::FUNC: {
            auto func = static_cast<SymFunc*>(expr.ptr);
            std::vector<SymExpr> newArgs;
            std::vector<Value> vals;
            bool allNumeric = true;
            for (auto& arg : func->args) {
                SymExpr collapsed = collapseSymFuncs(SymExpr(arg), fns, arities);
                newArgs.push_back(collapsed);
                
                if (isConstantExpr(collapsed)) {
                    try {
                        std::map<std::string, Value> emptyEnv;
                        SymbolicFuncResolver resolver = [&fns, &arities](const std::string& name, const std::vector<Value>& fnArgs) -> Value {
                            auto it = fns.find(name);
                            if (it != fns.end()) {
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
                        vals.push_back(evalUniversal(collapsed.ptr, emptyEnv, resolver));
                    } catch (const jc::EngineInterruptError&) {
                        throw;
                    } catch (...) {
                        allNumeric = false;
                    }
                } else {
                    allNumeric = false;
                }
            }

            // 所有参数都是纯数字 → 尝试调用实际函数求值
            if (allNumeric) {
                auto it = fns.find(func->name);
                if (it != fns.end()) {
                    try {
                        Value result = it->second(vals);
                        return result.asSymbolic();
                    }
                    catch (const jc::Jc2Error& e) {
                        if (e.errorClass == jc::err::MathErrorClass || e.errorClass == jc::err::CalculusErrorClass || e.errorClass == jc::err::SymbolicErrorClass)
                            throw;
                        // 类型不兼容：保留符号形式
                    }
                    catch (const std::runtime_error& e) {
                        std::string msg = e.what();
                        // 数学错误：传播给用户
                        if (msg.find("Math Error") != std::string::npos)
                            throw;
                        if (msg.find("CAS Error") != std::string::npos)
                            throw;
                        // 类型不兼容：保留符号形式
                    }
                }
            }

            // 无法求值，保留为符号函数节点
            std::vector<SymNode*> ptrs;
            for (auto& a : newArgs) ptrs.push_back(a.ptr);
            return SymExpr::makeFunc(func->name, std::move(ptrs));
        }
        default:
            return expr;
        }
    }

using namespace helpers;

struct OdeSolution {
    std::vector<double> t;
    std::vector<std::vector<double>> y;
    std::vector<std::vector<double>> d;
    int dim = 1;
    bool scalar = true;
    bool hermite = true;

    Value eval(double x) const {
        if (t.empty()) JC2_THROW(MathError, "ode solution is empty.");
        const double lo = std::min(t.front(), t.back());
        const double hi = std::max(t.front(), t.back());
        if (x < lo - 1e-12 || x > hi + 1e-12)
            JC2_THROW(MathError, "ode solution evaluated outside its interval.");
        const bool ascending = t.back() >= t.front();
        const size_t n = t.size();
        size_t i = 0;
        if (n > 1) {
            size_t a = 0, b = n - 1;
            while (b - a > 1) {
                size_t mid = (a + b) / 2;
                bool before = ascending ? (t[mid] <= x) : (t[mid] >= x);
                if (before) a = mid; else b = mid;
            }
            i = a;
            if (i + 1 >= n) i = n - 2;
        }
        std::vector<double> out(dim);
        if (n == 1 || x == t[i]) {
            for (int j = 0; j < dim; ++j) out[j] = y[i][j];
        } else {
            double h = t[i + 1] - t[i];
            double th = (x - t[i]) / h;
            if (!hermite) {
                for (int j = 0; j < dim; ++j) out[j] = y[i][j] + th * (y[i + 1][j] - y[i][j]);
            } else {
                double th2 = th * th, th3 = th2 * th;
                double h00 = 2 * th3 - 3 * th2 + 1;
                double h10 = th3 - 2 * th2 + th;
                double h01 = -2 * th3 + 3 * th2;
                double h11 = th3 - th2;
                for (int j = 0; j < dim; ++j)
                    out[j] = h00 * y[i][j] + h10 * h * d[i][j]
                           + h01 * y[i + 1][j] + h11 * h * d[i + 1][j];
            }
        }
        if (scalar) return Value(out[0]);
        return Value(RealMatrix(dim, 1, out));
    }
};

}  // namespace jc

#endif  // JC2_VM_INTERNAL_BUILTIN_PRELUDE_H

