#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::DictMemberOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 has / 1 get / 2 add / 3 pop / 4 remove
    Value self;
    Value key;
    Value valueArg;
    Value defaultVal;
    std::shared_ptr<KeyLookup> lookup;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(self);
        heap.markValue(key);
        heap.markValue(valueArg);
        heap.markValue(defaultVal);
        if (lookup) lookup->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        if (!lookup) {
            LookupMode mode = LookupMode::Has;
            if (kind == 1) mode = LookupMode::Get;
            else if (kind == 2) mode = LookupMode::Insert;
            else if (kind >= 3) mode = LookupMode::Erase;
            lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, self, key, valueArg, mode, kind == 1);
        }
        Step s = lookup->resume(std::move(input));
        if (s.kind != StepKind::Done) return s;
        Value out = std::move(s.value);
        if (kind == 1) {
            if (out.isUninit()) out = defaultVal;
        } else if (kind == 2 || kind == 4) {
            out = self;
        }
        return done(out);
    }
};

std::shared_ptr<Continuation> VM::makeDictMemberOperation(int kind, const Value& self, const std::vector<Value>& args) {
    if (!self.isObjType(ObjType::DICT) || args.empty()) return nullptr;
    const Value& key = args[0];
    if (!lookupNeedsContinuation(LookupContainer::Dict, self, key)) return nullptr;
    auto call = std::make_shared<DictMemberOp>();
    call->vm = this;
    call->kind = kind;
    call->self = self;
    call->key = key;
    if (kind == 2 && args.size() > 1) call->valueArg = args[1];
    if (kind == 1 && args.size() > 1 && !args[1].isUninit()) call->defaultVal = args[1];
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerDictMemberOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        return makeDictMemberOperation(kind, self, args);
    };
}
struct VM::ContainerInsertOp {
    VM* vm = nullptr;
    bool isSet = true;
    Value container;
    std::vector<Value> keys;
    std::vector<Value> values;
    size_t index = 0;
    std::shared_ptr<KeyLookup> lookup;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(container);
        for (auto& k : keys) heap.markValue(k);
        for (auto& v : values) heap.markValue(v);
        if (lookup) lookup->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        for (;;) {
            if (lookup) {
                Step s = lookup->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                lookup.reset();
                ++index;
                input = Value::none();
            }
            if (index >= keys.size()) return done(Value::none());
            Value writeVal = isSet ? Value::none() : values[index];
            lookup = std::make_shared<KeyLookup>(vm, isSet ? LookupContainer::Set : LookupContainer::Dict,
                                                 container, keys[index], writeVal,
                                                 LookupMode::Insert, false);
            Step s = lookup->resume(Value::none());
            if (s.kind != StepKind::Done) return s;
            lookup.reset();
            ++index;
        }
    }
};

std::shared_ptr<Continuation> VM::makeContainerInsertOperation(bool isSet, const Value& container,
                                                               std::vector<Value> keys, std::vector<Value> values) {
    if (keys.empty()) return nullptr;
    bool needed = false;
    for (auto& k : keys) {
        if (lookupNeedsContinuation(isSet ? LookupContainer::Set : LookupContainer::Dict, container, k)) {
            needed = true;
            break;
        }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ContainerInsertOp>();
    call->vm = this;
    call->isSet = isSet;
    call->container = container;
    call->keys = std::move(keys);
    call->values = std::move(values);
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

struct VM::SetAlgebraOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 union / 1 intersection / 2 difference / 3 symdiff / 4 subset / 5 superset / 6 disjoint
    Value a;
    Value b;
    Value result;
    std::vector<Value> keys;
    std::vector<Value> others;
    size_t index = 0;
    bool insertPhase = false;
    std::shared_ptr<KeyLookup> lookup;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(a);
        heap.markValue(b);
        heap.markValue(result);
        for (auto& v : keys) heap.markValue(v);
        for (auto& v : others) heap.markValue(v);
        if (lookup) lookup->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step startInsert() {
        lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Set, result, keys[index],
                                             Value::none(), LookupMode::Insert, false);
        return lookup->resume(Value::none());
    }

    Step resume(Value input) {
        for (;;) {
            if (lookup) {
                Step s = lookup->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                bool hit = s.value.isBool() ? s.value.asBool() : false;
                lookup.reset();
                input = Value::none();
                if (!insertPhase) {
                    bool keep = false;
                    if (kind == 0) keep = true;
                    else if (kind == 1) keep = hit;
                    else if (kind == 2) keep = !hit;
                    else if (kind == 3) keep = !hit;
                    else if (kind == 4) { if (!hit) return done(Value(false)); }
                    else if (kind == 5) { if (!hit) return done(Value(false)); }
                    else if (kind == 6) { if (hit) return done(Value(false)); }
                    if (kind >= 4) { ++index; continue; }
                    if (keep) {
                        insertPhase = true;
                        Step ins = startInsert();
                        if (ins.kind != StepKind::Done) return ins;
                        lookup.reset();
                    }
                    ++index;
                    insertPhase = false;
                    continue;
                }
                ++index;
                insertPhase = false;
                continue;
            }
            if (index >= keys.size()) {
                if (kind >= 4) return done(Value(true));
                return done(result);
            }
            if (others.empty()) {
                insertPhase = true;
                Step ins = startInsert();
                if (ins.kind != StepKind::Done) return ins;
                lookup.reset();
                ++index;
                insertPhase = false;
                continue;
            }
            lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Set, others[index], keys[index],
                                                 Value::none(), LookupMode::Has, false);
            Step s = lookup->resume(Value::none());
            if (s.kind != StepKind::Done) return s;
            lookup.reset();
            bool hit = s.value.isBool() ? s.value.asBool() : false;
            bool keep = (kind == 1) ? hit : !hit;
            if (kind >= 4) {
                if ((kind == 4 || kind == 5) && !hit) return done(Value(false));
                if (kind == 6 && hit) return done(Value(false));
                ++index;
                continue;
            }
            if (keep) {
                insertPhase = true;
                Step ins = startInsert();
                if (ins.kind != StepKind::Done) return ins;
                lookup.reset();
            }
            ++index;
            insertPhase = false;
        }
    }
};

std::shared_ptr<Continuation> VM::makeSetAlgebraOperation(int kind, const Value& a, const Value& b) {
    if (!a.isObjType(ObjType::SET) || !b.isObjType(ObjType::SET)) return nullptr;
    auto call = std::make_shared<SetAlgebraOp>();
    call->vm = this;
    call->kind = kind;
    call->a = a;
    call->b = b;
    auto collect = [](ObjSet* s, std::vector<Value>& out) {
        for (size_t i = 0; i < s->storageSize(); ++i) {
            if (!s->isAlive(i)) continue;
            out.push_back(s->keyAt(i));
        }
    };
    auto* sa = static_cast<ObjSet*>(a.asObj());
    auto* sb = static_cast<ObjSet*>(b.asObj());
    bool needed = false;
    for (size_t i = 0; i < sa->storageSize() && !needed; ++i) {
        if (sa->isAlive(i) && sa->keyAt(i).isInstance()) needed = true;
    }
    for (size_t i = 0; i < sb->storageSize() && !needed; ++i) {
        if (sb->isAlive(i) && sb->keyAt(i).isInstance()) needed = true;
    }
    if (!needed) return nullptr;
    auto* result = GcHeap::get().allocate<ObjSet>();
    call->result = Value(result);
    if (kind == 0) {
        collect(sa, call->keys);
        collect(sb, call->keys);
    } else if (kind == 3) {
        collect(sa, call->keys);
        collect(sb, call->keys);
        for (size_t i = 0; i < call->keys.size(); ++i) {
            call->others.push_back(i < static_cast<size_t>(sa->liveSize()) ? b : a);
        }
    } else if (kind == 4) {
        collect(sa, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(b); }
    } else if (kind == 5) {
        collect(sb, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(a); }
    } else if (kind == 6) {
        collect(sa, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(b); }
    } else {
        collect(sa, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(b); }
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerSetAlgebraOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        if (args.empty()) return std::shared_ptr<Continuation>();
        return makeSetAlgebraOperation(kind, self, args[0]);
    };
}

}  // namespace jc

