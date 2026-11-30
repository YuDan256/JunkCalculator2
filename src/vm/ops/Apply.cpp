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
        return false;
    }

    Step resume(Value input) {
        if (awaiting) return done(std::move(input));
        if (!spread()) JC2_THROW(TypeError, "apply() expects a list, set, or matrix.");
        Step s;
        s.kind = StepKind::Suspend;
        s.callee = f.asFunction();
        s.args = unpacked;
        awaiting = true;
        return s;
    }
};

std::shared_ptr<Continuation> VM::makeApplyOperation(const Value& self, const std::vector<Value>& args) {
    if (args.size() != 1 || !args[0].isFunctionClosure()) return nullptr;
    auto fn = args[0].asFunction();
    if (!fn->isBytecode()) return nullptr;
    if (!self.isObjType(ObjType::LIST) && !self.isObjType(ObjType::SET)
        && !self.isObjType(ObjType::REAL_MATRIX) && !self.isObjType(ObjType::COMPLEX_MATRIX)) {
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

