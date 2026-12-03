#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::IterCollect {
    VM* vm = nullptr;
    Value target;
    bool toSet = false;
    bool taskMode = false;
    int stage = 0;              // 0 初始 / 1 等 __iter__ / 2 等 __next__ / 3 插入集合
    bool awaiting = false;
    Value iter;
    std::vector<Value> collected;
    Value container;
    std::shared_ptr<KeyLookup> lookup;
    size_t index = 0;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        heap.markValue(iter);
        heap.markValue(container);
        for (auto& v : collected) heap.markValue(v);
        if (lookup) lookup->mark();
    }

    Step suspend(const Value& receiver, const char* method) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        return s;
    }
    Step taskStep() {
        Step s;
        s.kind = StepKind::TaskIterator;
        s.task = static_cast<ObjTask*>(target.asObj());
        return s;
    }
    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step beginInsert() {
        while (index < collected.size()) {
            lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Set, container, collected[index],
                                                 Value::none(), LookupMode::Insert, false);
            Step s = lookup->resume(Value::none());
            if (s.kind == StepKind::Done) { lookup.reset(); ++index; continue; }
            return s;
        }
        return done(container);
    }

    Step finish() {
        if (!toSet) {
            auto* list = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(list);
            list->vec = collected;
            return done(Value(list));
        }
        auto* set = GcHeap::get().allocate<ObjSet>();
        container = Value(set);
        stage = 3;
        index = 0;
        return beginInsert();
    }

    Step resume(Value input) {
        if (taskMode && (stage == 0 || stage == 2)) {
            if (stage == 0) {
                stage = 2;
                return taskStep();
            }
            if (input.isUninit()) return finish();
            collected.push_back(input);
            return taskStep();
        }
        if (stage == 0) {
            if (target.isObjType(ObjType::LIST) && toSet) {
                collected = static_cast<ObjList*>(target.asObj())->vec;
                return finish();
            }
            stage = 1;
            awaiting = true;
            return suspend(target, "__iter__");
        }
        if (stage == 3) {
            Step s = lookup->resume(std::move(input));
            if (s.kind == StepKind::Done) {
                lookup.reset();
                ++index;
                return beginInsert();
            }
            return s;
        }
        awaiting = false;
        if (stage == 1) {
            iter = std::move(input);
            if (!iter.isInstance()) return finish();
            auto* inst = iter.asInstance();
            if (inst->c_nativeNext) {
                while (true) {
                    Value nextVal = inst->c_nativeNext(inst);
                    if (nextVal.isUninit()) break;
                    collected.push_back(nextVal);
                }
                return finish();
            }
            stage = 2;
            awaiting = true;
            return suspend(iter, "__next__");
        }
        if (input.isNone()) return finish();
        collected.push_back(input);
        awaiting = true;
        return suspend(iter, "__next__");
    }
};

std::shared_ptr<Continuation> VM::makeIterCollectOperation(const Value& target, bool toSet) {
    if (target.isTask()) {
        // Task 走 TaskIterator Step，不调用 dunder。
    } else if (target.isInstance()) {
        auto [method, owner] = findDunder(target, "__iter__");
        (void)owner;
        if (!method) return nullptr;
    } else if (toSet && target.isObjType(ObjType::LIST)) {
        bool hasInstance = false;
        for (auto& v : static_cast<ObjList*>(target.asObj())->vec) {
            if (v.isInstance()) { hasInstance = true; break; }
        }
        if (!hasInstance) return nullptr;
    } else {
        return nullptr;
    }
    auto call = std::make_shared<IterCollect>();
    call->vm = this;
    call->target = target;
    call->toSet = toSet;
    call->taskMode = target.isTask();
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}
struct VM::ToArrayOp {
    VM* vm = nullptr;
    Value target;
    std::shared_ptr<Continuation> inner;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        if (inner && inner->mark) inner->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        if (!inner) inner = vm->makeIterCollectOperation(target, false);
        Step s = inner->resume(std::move(input));
        if (s.kind != StepKind::Done) return s;
        inner.reset();
        auto* L = static_cast<ObjList*>(s.value.asObj());
        std::vector<double> flat;
        flat.reserve(L->vec.size());
        for (auto& v : L->vec) flat.push_back(v.asFloat());
        return done(Value(RealMatrix(1, static_cast<int>(flat.size()), flat)));
    }
};

std::shared_ptr<Continuation> VM::makeToArrayOperation(const Value& target) {
    if (!target.isInstance() && !target.isTask()) return nullptr;
    if (target.isInstance()) {
        auto [method, owner] = findDunder(target, "__iter__");
        (void)owner;
        if (!method || !method->isBytecode()) return nullptr;
    }
    auto call = std::make_shared<ToArrayOp>();
    call->vm = this;
    call->target = target;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}


}  // namespace jc
