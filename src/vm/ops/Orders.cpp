#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::CompareOp {
    VM* vm = nullptr;
    Value a;
    Value b;
    int phase = 0;
    bool awaiting = false;
    bool hasLt = false;
    bool lessAB = false;
    bool lessBA = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(a);
        heap.markValue(b);
    }

    Step done(int sign) {
        Step s;
        s.kind = StepKind::Done;
        s.value = Value(sign);
        return s;
    }
    Step suspend(const Value& recv, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = recv;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step resume(Value input) {
        for (;;) {
            if (awaiting) {
                awaiting = false;
                if ((phase == 3 || phase == 4) && input.isInstance()) {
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
                if (phase == 0) return done(VM::compareResultSign(input, "__cmp__"));
                if (phase == 1) return done(VM::compareResultSign(input, "__rcmp__"));
                if (phase == 2) return done(-VM::compareResultSign(input, "__cmp__"));
                if (phase == 3) { lessAB = vm->evaluateTruthiness(input); hasLt = true; phase = 4; continue; }
                if (phase == 4) { lessBA = vm->evaluateTruthiness(input); hasLt = true; phase = 5; continue; }
            }
            if (phase == 0) {
                if (a.isInstance()) {
                    auto f = vm->findDunder(a, "__cmp__");
                    if (f.first) { awaiting = true; return suspend(a, "__cmp__", b); }
                }
                phase = 1;
            } else if (phase == 1) {
                if (b.isInstance()) {
                    auto f = vm->findDunder(b, "__rcmp__");
                    if (f.first) { awaiting = true; return suspend(b, "__rcmp__", a); }
                }
                phase = 2;
            } else if (phase == 2) {
                if (b.isInstance()) {
                    auto f = vm->findDunder(b, "__cmp__");
                    if (f.first) { awaiting = true; return suspend(b, "__cmp__", a); }
                }
                phase = 3;
            } else if (phase == 3) {
                if (a.isInstance()) {
                    auto f = vm->findDunder(a, "__lt__");
                    if (f.first) { hasLt = true; awaiting = true; return suspend(a, "__lt__", b); }
                }
                phase = 4;
            } else if (phase == 4) {
                if (b.isInstance()) {
                    auto f = vm->findDunder(b, "__lt__");
                    if (f.first) { hasLt = true; awaiting = true; return suspend(b, "__lt__", a); }
                }
                phase = 5;
            } else {
                if (hasLt) {
                    if (lessAB) return done(-1);
                    if (lessBA) return done(1);
                    if (Value::equals(a, b)) return done(0);
                    JC2_THROW(TypeError, "Values are not totally ordered with __lt__/__eq__: " + a.typeName() + " and " + b.typeName() + ".");
                }
                return done(vm->compareValues(a, b));
            }
        }
    }
};

struct VM::OrderOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 sort / 1 min / 2 max
    Value list;
    std::vector<Value> items;
    std::vector<Value> sorted;
    size_t i = 0;
    size_t j = 0;
    Value best;
    std::shared_ptr<CompareOp> cmp;
    Value cmpValue;
    bool awaitingCmp = false;
    bool sourceIsString = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(best);
        for (auto& v : items) heap.markValue(v);
        for (auto& v : sorted) heap.markValue(v);
        heap.markValue(cmpValue);
        if (cmp) cmp->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step runCompare(Value lhs, Value rhs) {
        cmp = std::make_shared<CompareOp>();
        cmp->vm = vm;
        cmp->a = std::move(lhs);
        cmp->b = std::move(rhs);
        return cmp->resume(Value::none());
    }

    void handleSign(int sign) {
        if (kind == 1 || kind == 2) {
            if ((kind == 2 && sign > 0) || (kind == 1 && sign < 0)) best = items[i];
            ++i;
            return;
        }
        if (sign <= 0) {
            sorted.insert(sorted.begin() + static_cast<std::ptrdiff_t>(j), items[i]);
            ++i;
            j = sorted.size();
        } else {
            --j;
        }
    }

    Step resume(Value input) {
        for (;;) {
            if (awaitingCmp) {
                awaitingCmp = false;
                int sign = vm->compareResultSign(input, "sort() comparator");
                handleSign(sign);
                input = Value::none();
                continue;
            }
            if (cmp) {
                Step s = cmp->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                int sign = s.value.asInt32();
                cmp.reset();
                input = Value::none();
                handleSign(sign);
                continue;
            }
            if (kind == 1 || kind == 2) {
                if (i >= items.size()) return done(best);
                Step s = runCompare(items[i], best);
                if (s.kind != StepKind::Done) return s;
                handleSign(s.value.asInt32());
                cmp.reset();
                continue;
            }
            if (i >= items.size()) {
                if (kind == 3 && sourceIsString) {
                    std::string out;
                    for (auto& v : sorted) out += v.asString();
                    return done(Value(out));
                }
                if (kind == 3) {
                    auto* out = GcHeap::get().allocate<ObjList>();
                    GcObjGuard guard(out);
                    out->vec = sorted;
                    return done(Value(out));
                }
                static_cast<ObjList*>(list.asObj())->vec = sorted;
                return done(list);
            }
            if (j == 0) {
                sorted.insert(sorted.begin(), items[i]);
                ++i;
                j = sorted.size();
                continue;
            }
            if (cmpValue.isFunctionClosure() && cmpValue.asFunction()->isBytecode()) {
                Step s;
                s.kind = StepKind::Suspend;
                s.callee = cmpValue.asFunction();
                s.args = {sorted[j - 1], items[i]};
                awaitingCmp = true;
                return s;
            }
            Step s = runCompare(sorted[j - 1], items[i]);
            if (s.kind != StepKind::Done) return s;
            handleSign(s.value.asInt32());
            cmp.reset();
        }
    }
};

std::shared_ptr<Continuation> VM::makeOrderOperation(int kind, const Value& self, const std::vector<Value>& args) {
    if (kind == 0 && !self.isObjType(ObjType::LIST)) return nullptr;
    if ((kind == 1 || kind == 2) && !self.isObjType(ObjType::LIST) && !self.isObjType(ObjType::SET)) return nullptr;
    if (kind == 3 && !self.isObjType(ObjType::LIST) && !self.isString()
        && !self.isObjType(ObjType::REAL_MATRIX) && !self.isObjType(ObjType::COMPLEX_MATRIX)) {
        return nullptr;
    }
    auto call = std::make_shared<OrderOp>();
    call->vm = this;
    call->kind = kind;
    call->list = self;
    if (!args.empty() && args[0].isFunctionClosure() && args[0].asFunction()->isBytecode()) {
        call->cmpValue = args[0];
    }
    if (self.isObjType(ObjType::LIST)) {
        call->items = static_cast<ObjList*>(self.asObj())->vec;
    } else if (self.isString()) {
        auto* objStr = self.asObjString();
        call->sourceIsString = true;
        if (objStr->isAscii) {
            for (char ch : objStr->str) call->items.push_back(Value(std::string(1, ch)));
        } else {
            for (size_t ci = 0; ci < objStr->charLength; ++ci) {
                call->items.push_back(Value(utf8::substring(objStr->str, ci, 1, false)));
            }
        }
    } else if (self.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
        for (int r = 0; r < m.getRows(); ++r)
            for (int c = 0; c < m.getCols(); ++c) call->items.push_back(Value(m(r, c)));
    } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
        for (int r = 0; r < m.getRows(); ++r)
            for (int c = 0; c < m.getCols(); ++c) call->items.push_back(Value(m(r, c)));
    } else {
        auto* s = static_cast<ObjSet*>(self.asObj());
        for (size_t idx = 0; idx < s->storageSize(); ++idx) {
            if (s->isAlive(idx)) call->items.push_back(s->keyAt(idx));
        }
    }
    bool needed = !call->cmpValue.isNone();
    for (auto& v : call->items) {
        if (v.isInstance()) { needed = true; break; }
    }
    if (!needed || call->items.empty()) return nullptr;
    if (kind == 0 || kind == 3) {
        call->sorted.push_back(call->items[0]);
        call->i = 1;
        call->j = call->sorted.size();
    } else {
        call->best = call->items[0];
        call->i = 1;
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerOrderOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        (void)args;
        return makeOrderOperation(kind, self, args);
    };
}

struct VM::JoinOp {
    VM* vm = nullptr;
    Value self;
    std::string delim;
    std::vector<Value> items;
    std::string out;
    size_t index = 0;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(self);
        for (auto& v : items) heap.markValue(v);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        for (;;) {
            if (awaiting) {
                awaiting = false;
                if (input.isString()) out += input.asString();
                else out += input.toString();
                ++index;
                continue;
            }
            if (index >= items.size()) return done(Value(out));
            if (index > 0) out += delim;
            const Value& e = items[index];
            if (e.isInstance()) {
                auto f = vm->findDunder(e, "__str__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = e;
                    s.method = "__str__";
                    awaiting = true;
                    return s;
                }
                auto r = vm->findDunder(e, "__repr__");
                if (r.first && r.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = e;
                    s.method = "__repr__";
                    awaiting = true;
                    return s;
                }
            }
            if (e.isString()) out += e.asString();
            else out += e.toString();
            ++index;
        }
    }
};

std::shared_ptr<Continuation> VM::makeJoinOperation(const Value& self, const std::vector<Value>& args) {
    if (args.empty() || !args[0].isString()) return nullptr;
    std::vector<Value> items;
    if (self.isObjType(ObjType::LIST)) {
        items = static_cast<ObjList*>(self.asObj())->vec;
    } else if (self.isObjType(ObjType::SET)) {
        auto* s = static_cast<ObjSet*>(self.asObj());
        for (size_t idx = 0; idx < s->storageSize(); ++idx) {
            if (s->isAlive(idx)) items.push_back(s->keyAt(idx));
        }
    } else {
        return nullptr;
    }
    bool needed = false;
    for (auto& e : items) {
        if (!e.isInstance()) continue;
        auto f = findDunder(e, "__str__");
        if (f.first && f.first->isBytecode()) { needed = true; break; }
        auto r = findDunder(e, "__repr__");
        if (r.first && r.first->isBytecode()) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<JoinOp>();
    call->vm = this;
    call->self = self;
    call->delim = args[0].asString();
    call->items = std::move(items);
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerJoinOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) {
        return makeJoinOperation(self, args);
    };
}
struct VM::TruthinessOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 not / 1 and / 2 or / 3 assert
    std::vector<Value> values;
    size_t index = 0;
    bool awaiting = false;
    std::string failMessage;

    void mark() {
        GcHeap& heap = GcHeap::get();
        for (auto& v : values) heap.markValue(v);
    }

    Step done(bool b) {
        Step s;
        s.kind = StepKind::Done;
        s.value = Value(b);
        return s;
    }

    Step next() {
        if (index >= values.size()) return done(kind == 1);
        const Value& v = values[index];
        if (v.isInstance()) {
            auto f = vm->findDunder(v, "__bool__");
            if (f.first) {
                if (f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = v;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
                return apply(vm->evaluateTruthiness(v));
            }
        }
        return apply(v.truthy());
    }

    Step apply(bool truth) {
        if (kind == 3) {
            if (!truth) JC2_THROW(RuntimeError, failMessage);
            return done(true);
        }
        if (kind == 0) return done(!truth);
        if (kind == 1) {
            if (!truth) return done(false);
            ++index;
            if (index >= values.size()) return done(true);
            return next();
        }
        if (truth) return done(true);
        ++index;
        if (index >= values.size()) return done(false);
        return next();
    }

    Step resume(Value input) {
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
            return apply(vm->evaluateTruthiness(input));
        }
        return next();
    }
};

std::shared_ptr<Continuation> VM::makeTruthinessOperation(int kind, const std::vector<Value>& args) {
    bool needed = false;
    for (auto& v : args) {
        if (!v.isInstance()) continue;
        auto f = findDunder(v, "__bool__");
        if (f.first) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<TruthinessOp>();
    call->vm = this;
    call->kind = kind;
    if (kind == 3) {
        call->failMessage = "Assertion Failed";
        if (args.size() > 1) {
            if (args[1].isString()) call->failMessage += ": " + args[1].asString();
            else call->failMessage += ": " + args[1].toString();
        }
        call->values = {args[0]};
    } else {
        call->values = args;
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

}  // namespace jc

