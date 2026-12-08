#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

struct VM::ApplyOp {
    VM* vm = nullptr;
    Value self;
    Value f;
    std::vector<Value> unpacked;
    bool awaiting = false;
    bool awaitingUnpack = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(self);
        heap.markValue(f);
        for (auto& v : unpacked) heap.markValue(v);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    void appendUnpacked(const Value& value) {
        if (!value.isObjType(ObjType::LIST)) {
            JC2_THROW(TypeError, "__unpack__() must return a list.");
        }
        for (auto& e : static_cast<ObjList*>(value.asObj())->vec) unpacked.push_back(e);
    }

    bool spread() {
        if (self.isObjType(ObjType::LIST)) {
            for (auto& e : static_cast<ObjList*>(self.asObj())->vec) unpacked.push_back(e);
            return true;
        }
        if (self.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(self.asObj())->entries()) unpacked.push_back(e);
            return true;
        }
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
            for (int c = 0; c < m.getCols(); ++c) unpacked.push_back(Value(m.getCol(c)));
            return true;
        }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
            for (int c = 0; c < m.getCols(); ++c) unpacked.push_back(Value(m.getCol(c)));
            return true;
        }
        if (self.isString()) {
            ObjString* s = self.asObjString();
            if (s->isAscii) {
                for (char ch : s->str) unpacked.push_back(Value(std::string(1, ch)));
            } else {
                for (size_t i = 0; i < s->charLength; ++i) {
                    unpacked.push_back(Value(utf8::substring(s->str, i, 1, false)));
                }
            }
            return true;
        }
        return false;
    }

    Step resume(Value input) {
        if (awaitingUnpack) {
            appendUnpacked(input);
            awaitingUnpack = false;
        } else if (awaiting) {
            return done(std::move(input));
        }
        bool didSpread = spread();
        if (!didSpread) {
            if (!self.isInstance()) {
                JC2_THROW(TypeError, "apply() expects a list, set, matrix, string, or an instance with __unpack__().");
            }
            bool found = false;
            Step step = vm->dispatchDunder(self, "__unpack__", {}, found);
            if (!found) JC2_THROW(TypeError, "apply() expects a list, set, matrix, string, or an instance with __unpack__().");
            if (step.kind == StepKind::Suspend) {
                awaitingUnpack = true;
                return step;
            }
            appendUnpacked(step.value);
        }

        if (f.asFunction()->isBytecode()) {
            Step s;
            s.kind = StepKind::Suspend;
            s.callee = f.asFunction();
            s.args = unpacked;
            awaiting = true;
            return s;
        }
        return done(helpers::safeCallValue(f, unpacked));
    }
};

std::shared_ptr<Continuation> VM::makeApplyOperation(const Value& self, const std::vector<Value>& args) {
    if (args.size() != 1 || !args[0].isFunctionClosure()) return nullptr;
    auto fn = args[0].asFunction();
    bool selfHasUnpack = self.isInstance() && findDunder(self, "__unpack__").first;
    if (!fn->isBytecode() && !selfHasUnpack) return nullptr;
    if (!self.isObjType(ObjType::LIST) && !self.isObjType(ObjType::SET)
        && !self.isObjType(ObjType::REAL_MATRIX) && !self.isObjType(ObjType::COMPLEX_MATRIX)
        && !self.isString() && !selfHasUnpack) {
        return nullptr;
    }
    auto call = std::make_shared<ApplyOp>();
    call->vm = this;
    call->self = self;
    call->f = args[0];
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerApplyOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) {
        return makeApplyOperation(self, args);
    };
}


}  // namespace jc

