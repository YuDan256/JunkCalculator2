#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::ListContainsOp {
    VM* vm = nullptr;
    Value list;
    Value needle;
    size_t index = 0;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(needle);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step suspend(const Value& receiver, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step resume(Value input) {
        const auto& vec = static_cast<ObjList*>(list.asObj())->vec;
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            if (vm->evaluateTruthiness(input)) return done(Value(true));
            ++index;
        }
        for (; index < vec.size(); ++index) {
            const Value& e = vec[index];
            if (needle.isString() && e.isString()) {
                if (needle.asString() == e.asString()) return done(Value(true));
                continue;
            }
            if (needle.isInstance() || e.isInstance()) {
                ObjClosure* method = nullptr;
                ObjClass* owner = nullptr;
                Value receiver;
                Value other;
                if (needle.isInstance()) {
                    auto found = vm->findDunder(needle, "__eq__");
                    method = found.first;
                    owner = found.second;
                    receiver = needle;
                    other = e;
                }
                if (!method && e.isInstance()) {
                    auto found = vm->findDunder(e, "__eq__");
                    method = found.first;
                    owner = found.second;
                    receiver = e;
                    other = needle;
                }
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(receiver, "__eq__", other);
                    }
                    // 边界：原生 dunder 由扩展实现，返回值按标量真值处理；语言无法定义原生
                    // dunder，因此这里不会同步执行脚本 __bool__。
                    if (vm->evaluateTruthiness(vm->callDunder(receiver, method, owner, {other}))) return done(Value(true));
                    continue;
                }
            }
            if (Value::equals(needle, e)) return done(Value(true));
        }
        return done(Value(false));
    }
};

std::shared_ptr<Continuation> VM::makeListContainsOperation(const Value& list, const Value& needle) {
    if (!list.isObjType(ObjType::LIST)) return nullptr;
    const auto& vec = static_cast<ObjList*>(list.asObj())->vec;
    bool needed = needle.isInstance();
    if (!needed) {
        for (auto& e : vec) {
            if (e.isInstance()) { needed = true; break; }
        }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ListContainsOp>();
    call->vm = this;
    call->list = list;
    call->needle = needle;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}
struct VM::ListScanOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 has / 1 indexOf / 2 count / 3 remove
    Value list;
    Value needle;
    size_t index = 0;
    int count = 0;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(needle);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step suspend(const Value& receiver, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step matched() {
        if (kind == 0) return done(Value(true));
        if (kind == 1) return done(Value::fromInt32(static_cast<int32_t>(index)));
        if (kind == 2) { ++count; ++index; return Step{}; }
        auto* l = static_cast<ObjList*>(list.asObj());
        l->vec.erase(l->vec.begin() + static_cast<std::ptrdiff_t>(index));
        return done(list);
    }

    Step resume(Value input) {
        auto* l = static_cast<ObjList*>(list.asObj());
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            if (vm->evaluateTruthiness(input)) {
                if (kind == 2) { ++count; ++index; }
                else return matched();
            } else {
                ++index;
            }
        }
        for (; index < l->vec.size(); ++index) {
            const Value& e = l->vec[index];
            bool eq = false;
            if (needle.isString() && e.isString()) {
                eq = needle.asString() == e.asString();
            } else if (needle.isInstance() || e.isInstance()) {
                ObjClosure* method = nullptr;
                ObjClass* owner = nullptr;
                Value receiver;
                Value other;
                if (needle.isInstance()) {
                    auto found = vm->findDunder(needle, "__eq__");
                    method = found.first; owner = found.second; receiver = needle; other = e;
                }
                if (!method && e.isInstance()) {
                    auto found = vm->findDunder(e, "__eq__");
                    method = found.first; owner = found.second; receiver = e; other = needle;
                }
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(receiver, "__eq__", other);
                    }
                    eq = vm->evaluateTruthiness(vm->callDunder(receiver, method, owner, {other}));
                } else {
                    eq = Value::equals(needle, e);
                }
            } else {
                eq = Value::equals(needle, e);
            }
            if (eq) {
                if (kind == 2) { ++count; continue; }
                return matched();
            }
        }
        if (kind == 0) return done(Value(false));
        if (kind == 1) return done(Value::fromInt32(-1));
        if (kind == 2) return done(Value::fromInt32(count));
        JC2_THROW(RuntimeError, "remove() value not found.");
    }
};

std::shared_ptr<Continuation> VM::makeListScanOperation(int kind, const Value& list, const Value& needle) {
    if (!list.isObjType(ObjType::LIST)) return nullptr;
    const auto& vec = static_cast<ObjList*>(list.asObj())->vec;
    bool needed = needle.isInstance();
    if (!needed) {
        for (auto& e : vec) {
            if (e.isInstance()) { needed = true; break; }
        }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ListScanOp>();
    call->vm = this;
    call->kind = kind;
    call->list = list;
    call->needle = needle;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerListScanOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        if (args.empty()) return std::shared_ptr<Continuation>();
        return makeListScanOperation(kind, self, args[0]);
    };
}

struct VM::ListUniqueOp {
    VM* vm = nullptr;
    Value list;
    size_t i = 0;
    size_t j = 0;
    bool awaiting = false;
    std::vector<Value> kept;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        for (auto& v : kept) heap.markValue(v);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step suspend(const Value& receiver, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step resume(Value input) {
        auto* l = static_cast<ObjList*>(list.asObj());
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            if (vm->evaluateTruthiness(input)) { ++i; j = 0; }
            else { ++j; }
        }
        for (;;) {
            if (i >= l->vec.size()) {
                auto* out = GcHeap::get().allocate<ObjList>();
                GcObjGuard guard(out);
                out->vec = kept;
                return done(Value(out));
            }
            if (j >= kept.size()) {
                kept.push_back(l->vec[i]);
                ++i;
                j = 0;
                continue;
            }
            const Value& a = l->vec[i];
            const Value& b = kept[j];
            bool eq = false;
            if (a.isString() && b.isString()) {
                eq = a.asString() == b.asString();
            } else if (a.isInstance() || b.isInstance()) {
                ObjClosure* method = nullptr;
                ObjClass* owner = nullptr;
                Value receiver;
                Value other;
                if (a.isInstance()) {
                    auto found = vm->findDunder(a, "__eq__");
                    method = found.first; owner = found.second; receiver = a; other = b;
                }
                if (!method && b.isInstance()) {
                    auto found = vm->findDunder(b, "__eq__");
                    method = found.first; owner = found.second; receiver = b; other = a;
                }
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(receiver, "__eq__", other);
                    }
                    eq = vm->evaluateTruthiness(vm->callDunder(receiver, method, owner, {other}));
                } else {
                    eq = Value::equals(a, b);
                }
            } else {
                eq = Value::equals(a, b);
            }
            if (eq) { ++i; j = 0; }
            else { ++j; }
        }
    }
};

std::shared_ptr<Continuation> VM::makeListUniqueOperation(const Value& list) {
    if (!list.isObjType(ObjType::LIST)) return nullptr;
    bool needed = false;
    for (auto& v : static_cast<ObjList*>(list.asObj())->vec) {
        if (v.isInstance()) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ListUniqueOp>();
    call->vm = this;
    call->list = list;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerListUniqueOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) {
        (void)args;
        return makeListUniqueOperation(self);
    };
}




}  // namespace jc

