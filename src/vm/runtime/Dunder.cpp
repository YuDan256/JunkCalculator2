#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "memory/GcHeap.h"

namespace jc {

std::pair<ObjClosure*, ObjClass*> VM::findDunder(const Value& val, const std::string& name) {
    if (!val.isInstance()) return {nullptr, nullptr};
    auto inst = val.asInstance();
    // ★ dunder 只在类域解析（docs/OOP_MODEL_DESIGN.md §2.1）：语言协议不看实例袋子里的那份，
    //   `d.__len__ = f` 对 `len(d)` 无效（与 Python 一致）。
    auto c = inst->classDef;
    while (c) {
        const PropertyDescriptor* pit = c->findMember(name);
        if (pit && !pit->is_static && pit->val.isFunctionClosure()) {
            return {pit->val.asFunction(), c};
        }
        c = c->parent;
    }
    return {nullptr, nullptr};
}

bool VM::evaluateTruthiness(const Value& val) {
    if (val.isInstance()) {
        auto [method, owner] = findDunder(val, DUNDER_BOOL);
        if (method) {
            return callDunder(val, method, owner, {}).truthy();
        }
    }
    return val.truthy();
}

Value VM::callDunder(const Value& obj, ObjClosure* method, ObjClass* ownerClass, const std::vector<Value>& args) {
    std::vector<Value> rootedArgs = args;
    std::vector<std::unique_ptr<GcValueGuard>> guards;
    for (auto& arg : rootedArgs) guards.push_back(std::make_unique<GcValueGuard>(arg));

    auto inst = obj.asInstance();
    if (method->isNative() && !method->isBytecode()) {
        helpers::nativeSelfStack.push_back(Value(inst));
        helpers::nativeClassStack.push_back(Value(ownerClass));
        pendingCallRefs.clear();
        Value result;
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            // ★ 统一调用约定：有 rest/仅关键字/kwargs 的 native 方法，把展开的位置参数收集成 list。
            bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
            if (hasRest) {
                std::vector<Value> aligned = alignArguments(static_cast<int>(rootedArgs.size()), 0, rootedArgs.data(), method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
                result = fn(aligned);
            } else {
                result = fn(rootedArgs);
            }
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
        return result;
    } else if (method->isBytecode()) {
        Invocation invocation;
        invocation.fnIdx = method->compiledFnIndex;
        invocation.closure = method;
        invocation.self = obj;
        invocation.ownerClass = Value(ownerClass);
        invocation.args = rootedArgs;
        invocation.sink = ReturnSink{};
        return invoke(invocation);
    }
    JC2_THROW(RuntimeError, "Dunder method is not callable.");
}



// ★ 三向比较的返回值校验：必须是实数（bool 不算），NaN 视为非法。
int VM::compareResultSign(const Value& r, const std::string& who) {
    if (r.isBool() || !(r.isNumber() || r.isBigInt() || r.isObjType(ObjType::FRACTION)) || std::isnan(r.asFloat())) {
        JC2_THROW(TypeError, who + " must return a real number (-1, 0 or 1).");
    }
    double d = r.asFloat();
    return d < 0 ? -1 : (d > 0 ? 1 : 0);
}

bool VM::hasCmpProtocol(const Value& v) {
    return v.isInstance() && (findDunder(v, DUNDER_CMP).first || findDunder(v, DUNDER_RCMP).first);
}

// ★ 边界：本函数同步执行实例的 __cmp__/__rcmp__/__lt__。调用方必须先调度脚本 dunder
//   （OrderOp/CompareOp 已如此；JIT callout 对实例直接请求去优化）。这里只应接到原生
//   dunder 或非实例值，原生 dunder 的返回值按标量处理。
int VM::compareValues(const Value& a, const Value& b) {
    if (a.isInstance()) {
        auto [m, owner] = findDunder(a, DUNDER_CMP);
        if (m) return compareResultSign(callDunder(a, m, owner, { b }), DUNDER_CMP);
    }
    if (b.isInstance()) {
        auto [m, owner] = findDunder(b, DUNDER_RCMP);
        if (m) return compareResultSign(callDunder(b, m, owner, { a }), DUNDER_RCMP);
        auto [m2, o2] = findDunder(b, DUNDER_CMP);
        if (m2) return -compareResultSign(callDunder(b, m2, o2, { a }), DUNDER_CMP);
    }
    // __lt__ / __eq__ 组合提供自然序。sort / min / max / <=> 使用同一入口。
    bool hasLt = false;
    bool lessAB = false;
    bool lessBA = false;
    if (a.isInstance()) {
        auto [m, owner] = findDunder(a, DUNDER_LT);
        if (m) {
            hasLt = true;
            lessAB = evaluateTruthiness(callDunder(a, m, owner, { b }));
        }
    }
    if (b.isInstance()) {
        auto [m, owner] = findDunder(b, DUNDER_LT);
        if (m) {
            hasLt = true;
            lessBA = evaluateTruthiness(callDunder(b, m, owner, { a }));
        }
    }
    if (hasLt) {
        if (lessAB) return -1;
        if (lessBA) return 1;
        if (Value::equals(a, b)) return 0;
        JC2_THROW(TypeError, "Values are not totally ordered with __lt__/__eq__: " + a.typeName() + " and " + b.typeName() + ".");
    }
    auto orderable = [](const Value& v) {
        return v.isNumber() || v.isBigInt() || v.isObjType(ObjType::FRACTION) || v.isString();
    };
    if (!orderable(a) || !orderable(b) || a.isString() != b.isString()) {
        JC2_THROW(TypeError, "Values are not orderable with '<=>': " + a.typeName() + " and " + b.typeName() + ".");
    }
    if (Value::equals(a, b)) return 0;
    if (a < b) return -1;
    if (b < a) return 1;
    JC2_THROW(TypeError, "Values are not orderable with '<=>': " + a.typeName() + " and " + b.typeName() + ".");
}


}  // namespace jc

