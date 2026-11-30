#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::CallbackOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 map / 1 filter / 2 any / 3 all / 4 countIf / 5 reduce
    Value list;
    std::vector<Value> items;
    ObjClosure* fn = nullptr;
    size_t index = 0;
    std::vector<Value> out;
    int count = 0;
    Value acc;
    bool haveAcc = false;
    bool dictMode = false;
    Value dictResult;
    std::shared_ptr<KeyLookup> insertLookup;
    bool awaitingCall = false;
    bool awaitingTruth = false;
    bool groupInsert = false;
    bool stringMode = false;
    bool setMode = false;
    Value setContainer;
    std::shared_ptr<Continuation> setInner;
    int matrixKind = 0;
    int matrixRows = 1;
    int matrixCols = 1;
    Value groupKey;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(acc);
        heap.markValue(groupKey);
        heap.markValue(dictResult);
        heap.markValue(setContainer);
        for (auto& v : items) heap.markValue(v);
        for (auto& v : out) heap.markValue(v);
        if (insertLookup) insertLookup->mark();
        if (setInner && setInner->mark) setInner->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step finishList() {
        auto* l = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(l);
        l->vec = out;
        return done(Value(l));
    }

    Step finishSet() {
        auto* s = GcHeap::get().allocate<ObjSet>();
        GcObjGuard guard(s);
        setContainer = Value(s);
        setInner = vm->makeContainerInsertOperation(true, setContainer, out, {});
        if (!setInner) {
            for (auto& v : out) s->add(v);
            return done(setContainer);
        }
        Step st = setInner->resume(Value::none());
        if (st.kind != StepKind::Done) return st;
        setInner.reset();
        return done(setContainer);
    }

    Value listValue() {
        auto* l = GcHeap::get().allocate<ObjList>();
        l->vec = out;
        return Value(l);
    }

    bool pairOf(const Value& v, Value& k, Value& val) {
        if (!v.isObjType(ObjType::LIST)) return false;
        auto* l = static_cast<ObjList*>(v.asObj());
        if (l->vec.size() != 2) return false;
        k = l->vec[0];
        val = l->vec[1];
        return true;
    }

    void startInsert(const Value& k, const Value& val) {
        insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, k, val,
                                                  LookupMode::Insert, false);
    }

    int applyTruth(bool truth, Value& resultValue) {
        if (kind == 1) {
            if (truth) {
                if (dictMode) {
                    Value k, val;
                    if (!pairOf(items[index], k, val)) JC2_THROW(TypeError, "filter() item is not a pair.");
                    startInsert(k, val);
                    return 2;
                }
                out.push_back(items[index]);
            }
        } else if (kind == 2) {
            if (truth) { resultValue = Value(true); return 1; }
        } else if (kind == 3) {
            if (!truth) { resultValue = Value(false); return 1; }
        } else if (kind == 4) {
            if (truth) ++count;
        }
        ++index;
        return 0;
    }

    Step resume(Value input) {
        for (;;) {
            if (setInner) {
                Step s = setInner->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                setInner.reset();
                return done(setContainer);
            }
            if (insertLookup) {
                Step s = insertLookup->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                Value got = std::move(s.value);
                bool wasInsert = groupInsert;
                insertLookup.reset();
                if (kind == 8 && !wasInsert) {
                    if (got.isUninit()) {
                        auto* groupList = GcHeap::get().allocate<ObjList>();
                        groupList->vec.push_back(items[index]);
                        groupInsert = true;
                        insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, groupKey,
                                                                   Value(groupList), LookupMode::Insert, false);
                        Step is = insertLookup->resume(Value::none());
                        if (is.kind != StepKind::Done) return is;
                        insertLookup.reset();
                        groupInsert = false;
                    } else {
                        static_cast<ObjList*>(got.asObj())->vec.push_back(items[index]);
                    }
                    ++index;
                    input = Value::none();
                    continue;
                }
                groupInsert = false;
                ++index;
                input = Value::none();
                continue;
            }
            if (awaitingTruth) {
                awaitingTruth = false;
                if (input.isInstance()) {
                    auto f = vm->findDunder(input, "__bool__");
                    if (f.first && f.first->isBytecode()) {
                        Step s;
                        s.kind = StepKind::Suspend;
                        s.receiver = input;
                        s.method = "__bool__";
                        awaitingTruth = true;
                        return s;
                    }
                }
                Value r;
                int c = applyTruth(vm->evaluateTruthiness(input), r);
                if (c == 1) return done(r);
                if (c == 2) {
                    Step s = insertLookup->resume(Value::none());
                    if (s.kind != StepKind::Done) return s;
                    insertLookup.reset();
                    ++index;
                }
                continue;
            }
            if (awaitingCall) {
                awaitingCall = false;
                if (kind == 8) {
                    groupKey = input;
                    insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, groupKey,
                                                               Value::none(), LookupMode::Get, true);
                    Step gs = insertLookup->resume(Value::none());
                    if (gs.kind != StepKind::Done) return gs;
                    Value got = std::move(gs.value);
                    insertLookup.reset();
                    if (got.isUninit()) {
                        auto* groupList = GcHeap::get().allocate<ObjList>();
                        groupList->vec.push_back(items[index]);
                        groupInsert = true;
                        insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, groupKey,
                                                                   Value(groupList), LookupMode::Insert, false);
                        Step is = insertLookup->resume(Value::none());
                        if (is.kind != StepKind::Done) return is;
                        insertLookup.reset();
                        groupInsert = false;
                    } else {
                        static_cast<ObjList*>(got.asObj())->vec.push_back(items[index]);
                    }
                    ++index;
                    continue;
                }
                if (kind == 6 || kind == 7) {
                    Value k, v;
                    if (!pairOf(items[index], k, v)) JC2_THROW(TypeError, "dict key/value callback item is not a pair.");
                    Value nk = (kind == 6) ? k : input;
                    Value nv = (kind == 6) ? input : v;
                    startInsert(nk, nv);
                    Step s = insertLookup->resume(Value::none());
                    if (s.kind != StepKind::Done) return s;
                    insertLookup.reset();
                    ++index;
                    continue;
                }
                if (kind == 0) {
                    if (dictMode) {
                        Value k, val;
                        if (!pairOf(input, k, val)) JC2_THROW(TypeError, "map() callback must return a @[key, value] pair.");
                        startInsert(k, val);
                        Step s = insertLookup->resume(Value::none());
                        if (s.kind != StepKind::Done) return s;
                        insertLookup.reset();
                        ++index;
                        continue;
                    }
                    out.push_back(input);
                    ++index;
                    continue;
                }
                if (kind == 5) {
                    acc = input;
                    ++index;
                    continue;
                }
                bool truth = input.truthy();
                if (input.isInstance()) {
                    auto f = vm->findDunder(input, "__bool__");
                    if (f.first) {
                        if (f.first->isBytecode()) {
                            Step s;
                            s.kind = StepKind::Suspend;
                            s.receiver = input;
                            s.method = "__bool__";
                            awaitingTruth = true;
                            return s;
                        }
                        truth = vm->evaluateTruthiness(input);
                    }
                }
                Value r;
                int c = applyTruth(truth, r);
                if (c == 1) return done(r);
                if (c == 2) {
                    Step s = insertLookup->resume(Value::none());
                    if (s.kind != StepKind::Done) return s;
                    insertLookup.reset();
                    ++index;
                }
                continue;
            }
            if (index >= items.size()) {
                if (kind == 8) return done(dictResult);
                if (kind == 0 && matrixKind != 0) {
                    std::vector<double> rd;
                    std::vector<Complex> rc;
                    bool hasComp = false;
                    for (auto& v : out) {
                        if (!hasComp && v.isComplex()) {
                            hasComp = true;
                            for (double d : rd) rc.push_back(Complex(d));
                            rc.push_back(v.asComplex());
                            continue;
                        }
                        if (hasComp) {
                            try { rc.push_back(v.asComplex()); }
                            catch (...) { return done(listValue()); }
                        } else {
                            try { rd.push_back(v.asFloat()); }
                            catch (...) {
                                try {
                                    Complex c = v.asComplex();
                                    hasComp = true;
                                    for (double d : rd) rc.push_back(Complex(d));
                                    rc.push_back(c);
                                } catch (...) { return done(listValue()); }
                            }
                        }
                    }
                    if (hasComp) return done(Value(ComplexMatrix(matrixRows, matrixCols, rc)));
                    return done(Value(RealMatrix(matrixRows, matrixCols, rd)));
                }
                if (kind == 1 && matrixKind == 1) {
                    std::vector<double> kept;
                    for (auto& v : out) kept.push_back(v.asFloat());
                    int n = static_cast<int>(kept.size());
                    if (n == 0) return done(Value(RealMatrix(1, 0)));
                    return done(Value(RealMatrix(1, n, kept)));
                }
                if (kind == 1 && matrixKind == 2) {
                    std::vector<Complex> kept;
                    for (auto& v : out) kept.push_back(v.asComplex());
                    int n = static_cast<int>(kept.size());
                    if (n == 0) return done(Value(ComplexMatrix(1, 0)));
                    return done(Value(ComplexMatrix(1, n, kept)));
                }
                if (kind == 1 && stringMode) {
                    std::string kept;
                    for (auto& v : out) kept += v.asString();
                    return done(Value(kept));
                }
                if (setMode) return finishSet();
                if (kind == 0 || kind == 1 || kind == 6 || kind == 7) return dictMode ? done(dictResult) : finishList();
                if (kind == 2) return done(Value(false));
                if (kind == 3) return done(Value(true));
                if (kind == 5) {
                    if (!haveAcc) JC2_THROW(RuntimeError, "reduce() on empty.");
                    return done(acc);
                }
                return done(Value::fromInt32(count));
            }
            if (kind == 5 && !haveAcc) {
                acc = items[index];
                haveAcc = true;
                ++index;
                continue;
            }
            Step s;
            s.kind = StepKind::Suspend;
            s.callee = fn;
            if (kind == 6 || kind == 7) {
                Value k, v;
                if (!pairOf(items[index], k, v)) JC2_THROW(TypeError, "dict key/value callback item is not a pair.");
                s.args = {kind == 6 ? v : k};
            } else {
                s.args = (kind == 5) ? std::vector<Value>{acc, items[index]} : std::vector<Value>{items[index]};
            }
            awaitingCall = true;
            return s;
        }
    }
};


std::shared_ptr<Continuation> VM::makeCallbackOperation(int kind, const Value& self, const std::vector<Value>& args) {
    if (args.empty() || !args[0].isFunctionClosure()) return nullptr;
    auto fn = args[0].asFunction();
    if (!fn->isBytecode()) return nullptr;
    auto call = std::make_shared<CallbackOp>();
    call->vm = this;
    call->kind = kind;
    call->list = self;
    call->fn = fn;
    if (self.isObjType(ObjType::SET) && (kind == 0 || kind == 1)) call->setMode = true;
    if (kind == 8) {
        call->dictResult = Value(GcHeap::get().allocate<ObjDict>());
    }
    if (kind == 5 && args.size() > 1 && !args[1].isUninit() && !args[1].isNone()) {
        call->acc = args[1];
        call->haveAcc = true;
    }
    if (self.isObjType(ObjType::LIST)) {
        call->items = static_cast<ObjList*>(self.asObj())->vec;
    } else if (self.isObjType(ObjType::SET)) {
        auto* s = static_cast<ObjSet*>(self.asObj());
        for (size_t idx = 0; idx < s->storageSize(); ++idx) {
            if (s->isAlive(idx)) call->items.push_back(s->keyAt(idx));
        }
    } else if (self.isObjType(ObjType::DICT)) {
        auto* d = static_cast<ObjDict*>(self.asObj());
        call->dictMode = true;
        call->dictResult = Value(GcHeap::get().allocate<ObjDict>());
        for (size_t idx = 0; idx < d->storageSize(); ++idx) {
            if (!d->isAlive(idx)) continue;
            auto* pair = GcHeap::get().allocate<ObjList>();
            pair->vec.push_back(d->keyAt(idx));
            pair->vec.push_back(d->values[idx]);
            pair->is_frozen = true;
            call->items.push_back(Value(pair));
        }
    } else if (self.isString()) {
        auto* objStr = self.asObjString();
        if (objStr->isAscii) {
            for (char ch : objStr->str) call->items.push_back(Value(std::string(1, ch)));
        } else {
            for (size_t ci = 0; ci < objStr->charLength; ++ci) {
                call->items.push_back(Value(utf8::substring(objStr->str, ci, 1, false)));
            }
        }
        call->stringMode = (kind == 1);
    } else if (self.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
        call->matrixKind = 1;
        call->matrixRows = m.getRows();
        call->matrixCols = m.getCols();
        for (double d : m.rawData()) {
            call->items.push_back(Value(d));
        }
    } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
        call->matrixKind = 2;
        call->matrixRows = m.getRows();
        call->matrixCols = m.getCols();
        for (const auto& c : m.rawData()) {
            call->items.push_back(Value(c));
        }
    } else {
        return nullptr;
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerCallbackOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        return makeCallbackOperation(kind, self, args);
    };
}

}  // namespace jc

