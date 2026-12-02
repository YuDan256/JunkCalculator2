#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "memory/GcHeap.h"

namespace jc {

ObjUpVal* VM::captureUpvalue(int regIndex) {
    ObjUpVal* prevUpval = nullptr;
    ObjUpVal* upval = openUpvalues;
    while (upval != nullptr && upval->stackIndex > regIndex) {
        prevUpval = upval;
        upval = upval->nextOpen;
    }

    if (upval != nullptr && upval->stackIndex == regIndex) {
        return upval;
    }

    ObjUpVal* createdUpval = GcHeap::get().allocate<ObjUpVal>();
    createdUpval->location = &registers[regIndex];
    createdUpval->isRefBinding = true;
    createdUpval->isStackRef = true;
    createdUpval->stackIndex = regIndex;
    createdUpval->nextOpen = upval;

    if (prevUpval == nullptr) {
        openUpvalues = createdUpval;
    } else {
        prevUpval->nextOpen = createdUpval;
    }

    return createdUpval;
}


void VM::closeUpvalues(int lastRegIndex) {
    while (openUpvalues != nullptr && openUpvalues->stackIndex >= lastRegIndex) {
        ObjUpVal* upval = openUpvalues;
        upval->closed = *upval->location;
        upval->location = &upval->closed;
        openUpvalues = upval->nextOpen;
    }
}

void VM::populateRefParams(CallFrame& newFrame, const CompiledFunction* fn) {
    if (fn->refCount == 0) {
        newFrame.refParamsBase = -1;
        pendingCallRefs.clear();
        return;
    }

    // 在寄存器窗口末尾分配引用参数槽
    newFrame.refParamsBase = newFrame.registerBase + fn->localCount;

    int refIdx = 0;
    for (int i = 0; i < fn->maxArity; ++i) {
        if (i < static_cast<int>(fn->paramIsRef.size()) && fn->paramIsRef[i]) {
            ObjUpVal* providedRef = nullptr;
            bool providedIsConst = false;
            for (auto& pr : pendingCallRefs) {
                if (pr.argIndex == i) {
                    providedRef = pr.upval;
                    providedIsConst = pr.isConst;
                    break;
                }
            }
            bool isConstRefParam = i < static_cast<int>(fn->paramIsConst.size()) && fn->paramIsConst[i];
            if (providedIsConst && !isConstRefParam) {
                std::string paramName = i < static_cast<int>(fn->paramNames.size()) ? fn->paramNames[i] : "?";
                JC2_THROW(RuntimeError, "Cannot pass const variable to ref parameter '" + paramName + "'.");
            }
            if (providedRef) {
                registers[newFrame.refParamsBase + refIdx] = Value(providedRef);
            } else if (isConstRefParam) {
                // Read-only ref parameters may bind a temporary; writes are impossible.
                ObjUpVal* dummy = GcHeap::get().allocate<ObjUpVal>();
                dummy->closed = registers[newFrame.registerBase + i];
                dummy->location = &dummy->closed;
                registers[newFrame.refParamsBase + refIdx] = Value(dummy);
            } else {
                std::string paramName = i < static_cast<int>(fn->paramNames.size()) ? fn->paramNames[i] : "?";
                JC2_THROW(TypeError, "Cannot pass a non-lvalue to ref parameter '" + paramName + "'.");
            }
            refIdx++;
        }
    }
    pendingCallRefs.clear();
}


}  // namespace jc
