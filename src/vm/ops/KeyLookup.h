#ifndef JC2_VM_OPS_KEY_LOOKUP_H
#define JC2_VM_OPS_KEY_LOOKUP_H

#include "vm/VM.h"
#include "memory/GcHeap.h"

namespace jc {

// ============================================================================
// 可恢复的字典键查找
//
// 四个阶段：算哈希、扫描桶、比较候选、完成动作。用户的 __hash__ / __eq__ 需要
// 脚本执行时返回 Suspend，由主循环压入普通字节码帧；结果经 operationResult 回灌。
// 候选比较一旦跨越回调（表版本可能改变），就改为按元素下标线性推进，绝不重跑
// 已经比较过的候选——否则回调里修改同一个字典会出现无限重入。
// ============================================================================
struct VM::KeyLookup {
    enum class Phase { Hash, HashResume, Scan, Equal, EqualResume, Advance };

    VM* vm = nullptr;
    LookupContainer kind = LookupContainer::Dict;
    Value container;
    Value key;
    Value value;          // 插入模式下要写入的值；集合模式不使用
    LookupMode mode = LookupMode::Find;
    Phase phase = Phase::Hash;
    bool noThrow = false;
    bool linear = false;  // 表版本变过之后按下标推进
    size_t idx = 0;       // 当前候选的元素下标
    uint64_t hash = 0;
    uint64_t version = 0;
    KeyTable::Iterator it;

    KeyLookup(VM* v, LookupContainer k, Value c, Value keyVal, Value writeVal, LookupMode m, bool nt)
        : vm(v), kind(k), container(std::move(c)), key(std::move(keyVal)),
          value(std::move(writeVal)), mode(m), noThrow(nt) {}

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(container);
        heap.markValue(key);
        heap.markValue(value);
    }

    KeyTable& table() const {
        if (kind == LookupContainer::Set) return static_cast<ObjSet*>(container.asObj())->keys;
        return static_cast<ObjDict*>(container.asObj())->keyMap;
    }
    ObjDict* dict() const { return static_cast<ObjDict*>(container.asObj()); }
    ObjSet* set() const { return static_cast<ObjSet*>(container.asObj()); }

    Step suspend(const Value& receiver, const char* method, std::vector<Value> args) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = std::move(args);
        return s;
    }
    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step finishFound() {
        if (kind == LookupContainer::Set) {
            ObjSet* s = set();
            if (mode == LookupMode::Find || mode == LookupMode::Has) return done(Value(true));
            if (mode == LookupMode::Get) return done(Value::uninit());
            s->checkModify();
            if (mode == LookupMode::Erase || mode == LookupMode::Discard) {
                s->keys.eraseElement(idx);
                s->keys.compactIfNeeded();
            }
            return done(container);
        }
        ObjDict* d = dict();
        if (mode == LookupMode::Find || mode == LookupMode::Get) return done(d->values[idx]);
        if (mode == LookupMode::Has) return done(Value(true));
        if (mode == LookupMode::Erase || mode == LookupMode::Discard) {
            Value old = d->values[idx];
            d->checkModify();
            d->keyMap.eraseElement(idx);
            return done(old);
        }
        d->checkModify();
        vm->invalidateJITOnContainerReplace(d->values[idx], value);
        d->values[idx] = value;
        d->keyMap.compactIfNeeded();
        return done(value);
    }

    Step finishMissing() {
        if (kind == LookupContainer::Set) {
            ObjSet* s = set();
            if (mode == LookupMode::Find || mode == LookupMode::Has) return done(Value(false));
            if (mode == LookupMode::Get) return done(Value::uninit());
            s->checkModify();
            if (mode == LookupMode::Erase) {
                if (noThrow) return done(Value::uninit());
                JC2_THROW(RuntimeError, "Element " + key.toRepr() + " not found in Set.");
            }
            if (mode == LookupMode::Discard) return done(container);
            s->keys.appendHashed(key, hash);
            s->keys.compactIfNeeded();
            return done(container);
        }
        ObjDict* d = dict();
        if (mode == LookupMode::Insert) {
            vm->invalidateJITOnContainerReplace(Value::none(), value);
            d->appendWithHash(key, value, hash);
            d->keyMap.compactIfNeeded();
            return done(value);
        }
        if (mode == LookupMode::Has) return done(Value(false));
        if (mode == LookupMode::Get) return done(Value::uninit());
        if (mode == LookupMode::Discard) return done(container);
        if (noThrow) return done(Value::uninit());
        JC2_THROW(RuntimeError, "Key '" + key.toRepr() + "' not found.");
    }

    bool advanceCandidate() {
        if (linear) {
            for (size_t i = idx + 1; i < table().storageSize(); ++i) {
                if (!table().isAlive(i)) continue;
                idx = i;
                return true;
            }
            return false;
        }
        it = table().nextHashed(it, hash);
        if (it.atEnd) return false;
        idx = it.second;
        return true;
    }

    Step resume(Value input) {
        for (;;) {
            switch (phase) {
            case Phase::Hash: {
                auto [method, owner] = vm->findDunder(key, "__hash__");
                (void)owner;
                if (method) {
                    phase = Phase::HashResume;
                    return suspend(key, "__hash__", {});
                }
                hash = static_cast<uint64_t>(ValueHasher{}(key));
                phase = Phase::Scan;
                break;
            }
            case Phase::HashResume: {
                size_t h = 0;
                if (hashFromDunderResult(input, h)) {
                    hash = h;
                } else if (key.isInstance() && key.asInstance()->is_frozen) {
                    hash = frozenInstanceHash(key.asInstance());
                } else {
                    errUnhashable();
                }
                phase = Phase::Scan;
                break;
            }
            case Phase::Scan: {
                it = table().findHashed(hash);
                version = table().version();
                if (it.atEnd) return finishMissing();
                idx = it.second;
                phase = Phase::Equal;
                break;
            }
            case Phase::Equal: {
                Value candidate = table().keyAt(idx);
                if (key.isInstance()) {
                    auto [method, owner] = vm->findDunder(key, "__eq__");
                    (void)owner;
                    if (method) {
                        phase = Phase::EqualResume;
                        return suspend(key, "__eq__", {candidate});
                    }
                }
                if (candidate.isInstance()) {
                    auto [method, owner] = vm->findDunder(candidate, "__eq__");
                    (void)owner;
                    if (method) {
                        phase = Phase::EqualResume;
                        return suspend(candidate, "__eq__", {key});
                    }
                }
                if (Value::equals(key, candidate)) return finishFound();
                phase = Phase::Advance;
                break;
            }
            case Phase::EqualResume: {
                // 与 Value::equals 同一口径：__eq__ 返回值按真值判定（__bool__ 仍同步）。
                bool equal = input.truthy();
                if (version != table().version()) {
                    linear = true;   // 表变过：丢弃本次比较，从下一个下标重新开始
                    phase = Phase::Advance;
                    break;
                }
                if (equal) return finishFound();
                phase = Phase::Advance;
                break;
            }
            case Phase::Advance: {
                if (!advanceCandidate()) return finishMissing();
                phase = Phase::Equal;
                break;
            }
            }
        }
    }
};

}  // namespace jc

#endif  // JC2_VM_OPS_KEY_LOOKUP_H

