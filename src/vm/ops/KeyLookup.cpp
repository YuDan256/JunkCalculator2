#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

bool VM::lookupNeedsContinuation(LookupContainer kind, const Value& container, const Value& key) const {
    if (key.isInstance()) return true;
    const KeyTable& t = (kind == LookupContainer::Set)
        ? static_cast<ObjSet*>(container.asObj())->keys
        : static_cast<ObjDict*>(container.asObj())->keyMap;
    return t.hasInstanceKeys();
}

void VM::startKeyLookupFrame(CallFrame* frame, LookupContainer kind, const Value& container,
                             const Value& key, const Value& value, LookupMode mode,
                             bool noThrow, int sinkRegister, int resumeIp) {
    auto lookup = std::make_shared<KeyLookup>(this, kind, container, key, value, mode, noThrow);
    auto op = std::make_shared<Continuation>();
    op->resume = [lookup](Value input) { return lookup->resume(std::move(input)); };
    op->mark = [lookup]() { lookup->mark(); };
    op->sinkRegister = sinkRegister;
    op->resumeIp = resumeIp;
    frame->operation = std::move(op);
}

void VM::registerSetMethodOperation(ObjClosure* closure, LookupMode mode) {
    nativeOperationFactories[closure] = [this, mode](const Value& self, const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
        if (!self.isObjType(ObjType::SET) || args.size() != 1) return nullptr;
        if (!lookupNeedsContinuation(LookupContainer::Set, self, args[0])) return nullptr;
        auto lookup = std::make_shared<KeyLookup>(this, LookupContainer::Set, self, args[0], Value::none(), mode, false);
        auto op = std::make_shared<Continuation>();
        op->resume = [lookup](Value input) { return lookup->resume(std::move(input)); };
        op->mark = [lookup]() { lookup->mark(); };
        return op;
    };
}

void VM::deliverToOperationOwner(const Value& result) {
    if (frameCount > 0 && frames[frameCount - 1].operation) {
        frames[frameCount - 1].operationResult = result;
    }
}

// ============================================================================
// 可恢复的协议调用：len / str / print
//
// 与键查找同一套挂起机制。len 与 str 只挂起一次；print 逐个参数挂起，等全部
// __str__ 完成后再一次性输出，避免边算边写导致半行输出。
// ============================================================================

}  // namespace jc

