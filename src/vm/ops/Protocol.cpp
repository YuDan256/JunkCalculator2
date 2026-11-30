#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::ProtocolCall {
    VM* vm = nullptr;
    ProtocolKind kind = ProtocolKind::Len;
    Value target;                  // Len / Str 的参数
    std::vector<Value> items;      // Print 的原始参数
    std::vector<Value> rendered;   // Print/Format 已完成的片段（原始值或 __str__ 的结果）
    std::string formatText;        // Format 的格式串
    size_t index = 0;
    bool awaiting = false;
    std::string sep = " ";
    std::string end = "\n";

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        for (auto& v : items) heap.markValue(v);
        for (auto& v : rendered) heap.markValue(v);
    }

    Step suspend(const Value& receiver, const char* method) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        return s;
    }
    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        if (kind == ProtocolKind::Len || kind == ProtocolKind::Str) {
            if (awaiting) return done(input);
            auto [method, owner] = vm->findDunder(target, kind == ProtocolKind::Len ? "__len__" : "__str__");
            if (!method) return done(Value::none());
            if (!method->isBytecode()) return done(vm->callDunder(target, method, owner, {}));
            awaiting = true;
            return suspend(target, kind == ProtocolKind::Len ? "__len__" : "__str__");
        }
        if (awaiting) {
            rendered.push_back(input);
            awaiting = false;
        }
        for (;;) {
            if (index >= items.size()) {
                if (kind == ProtocolKind::Format) {
                    auto* list = GcHeap::get().allocate<ObjList>();
                    GcObjGuard guard(list);
                    list->vec = rendered;
                    auto formatIt = vm->nativeBuiltins.find("format");
                    if (formatIt == vm->nativeBuiltins.end()) return done(Value::none());
                    return done(formatIt->second({Value(formatText), Value(list)}));
                }
                for (size_t i = 0; i < rendered.size(); ++i) {
                    if (i > 0) std::cout << sep;
                    std::cout << rendered[i];
                }
                std::cout << end << std::flush;
                return done(Value::none());
            }
            Value v = items[index++];
            if (v.isInstance()) {
                auto [method, owner] = vm->findDunder(v, "__str__");
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(v, "__str__");
                    }
                    // 原生 __str__ 无需挂起，直接求值并沿用其结果。
                    rendered.push_back(vm->callDunder(v, method, owner, {}));
                    continue;
                }
            }
            rendered.push_back(v);
        }
    }
};

std::shared_ptr<Continuation> VM::makeProtocolOperation(ProtocolKind kind, std::vector<Value> items,
                                                         std::string sep, std::string end) {
    bool needed = false;
    if (kind == ProtocolKind::Len || kind == ProtocolKind::Str) {
        if (items.size() != 1 || !items[0].isInstance()) return nullptr;
        auto [method, owner] = findDunder(items[0], kind == ProtocolKind::Len ? "__len__" : "__str__");
        (void)owner;
        if (!method) return nullptr;
        needed = true;
    } else {
        for (auto& v : items) {
            if (!v.isInstance()) continue;
            auto [method, owner] = findDunder(v, "__str__");
            (void)owner;
            if (method) { needed = true; break; }
        }
        if (!needed) return nullptr;
    }
    auto call = std::make_shared<ProtocolCall>();
    call->vm = this;
    call->kind = kind;
    call->sep = std::move(sep);
    call->end = std::move(end);
    if (kind == ProtocolKind::Print) call->items = std::move(items);
    else call->target = items[0];
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

struct VM::DunderCall {
    VM* vm = nullptr;
    Value target;
    std::string methodName;
    std::vector<Value> args;
    bool awaiting = false;
    int postprocess = 0;   // 1 = __hash__ 结果按顶层哈希器归一

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        for (auto& v : args) heap.markValue(v);
    }

    Value applyPostprocess(Value v) {
        if (postprocess == 1) {
            size_t h = 0;
            if (hashFromDunderResult(v, h)) return Value(BigInt(static_cast<int64_t>(h)));
        } else if (postprocess == 2) {
            if (v.isString()) return v;
            return Value(v.toString());
        }
        return v;
    }

    Step resume(Value input) {
        Step step;
        if (awaiting) {
            step.kind = StepKind::Done;
            step.value = applyPostprocess(std::move(input));
            return step;
        }
        auto [method, owner] = vm->findDunder(target, methodName);
        if (!method) {
            step.kind = StepKind::Done;
            step.value = Value::none();
            return step;
        }
        if (!method->isBytecode()) {
            step.kind = StepKind::Done;
            step.value = applyPostprocess(vm->callDunder(target, method, owner, args));
            return step;
        }
        awaiting = true;
        step.kind = StepKind::Suspend;
        step.receiver = target;
        step.method = methodName;
        step.args = args;
        return step;
    }
};

std::shared_ptr<Continuation> VM::makeDunderOperation(const Value& target, const std::string& method, std::vector<Value> args, int postprocess) {
    if (!target.isInstance()) return nullptr;
    auto [found, owner] = findDunder(target, method);
    (void)owner;
    if (!found) return nullptr;
    auto call = std::make_shared<DunderCall>();
    call->vm = this;
    call->target = target;
    call->methodName = method;
    call->args = std::move(args);
    call->postprocess = postprocess;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

std::shared_ptr<Continuation> VM::makeFormatOperation(const std::string& fmt, std::vector<Value> items) {
    bool needed = false;
    for (auto& v : items) {
        if (!v.isInstance()) continue;
        auto [method, owner] = findDunder(v, "__str__");
        (void)owner;
        if (method) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ProtocolCall>();
    call->vm = this;
    call->kind = ProtocolKind::Format;
    call->formatText = fmt;
    call->items = std::move(items);
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}


void VM::registerLenMethodOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
        if (!args.empty()) return nullptr;
        return makeProtocolOperation(ProtocolKind::Len, {self}, " ", "\n");
    };
}


bool VM::scheduleProtocolDunder(const Value& self, ObjClosure* method, ObjClass* owner,
                                std::vector<Value> args, int dst,
                                ProtocolContinuation continuation, int& outDepth,
                                int resumeIp, int resumeRegister, int sign, int retryKwArgc,
                                ObjSpread* spread, int compareOp) {
    if (!method || !method->isBytecode()) return false;
    Invocation invocation;
    invocation.fnIdx = method->compiledFnIndex;
    invocation.closure = method;
    invocation.self = self;
    invocation.ownerClass = Value(owner);
    invocation.args = std::move(args);
    invocation.sink = ReturnSink{ReturnSink::Kind::Register, dst};
    invocation.continuation = continuation;
    invocation.continuationResumeIp = resumeIp;
    invocation.continuationResumeRegister = resumeRegister;
    invocation.continuationSign = sign;
    invocation.continuationKwArgc = retryKwArgc;
    invocation.continuationOwner = owner;
    invocation.continuationSpread = spread;
    invocation.continuationCompareOp = compareOp;
    outDepth = pushInvocationFrame(invocation);
    return true;
}


}  // namespace jc

