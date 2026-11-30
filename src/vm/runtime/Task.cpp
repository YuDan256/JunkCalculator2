#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "memory/GcHeap.h"

namespace jc {

void VM::suspendTask(ObjTask* task, const Value& yielded, int yieldRegister) {
    if (nonSuspendableDepth > 0) {
        JC2_THROW(RuntimeError, std::string("yield is not allowed in ") +
            (nonSuspendableContext ? nonSuspendableContext : "this context") + ".");
    }
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) return;
    int root = taskRootDepth;
    int rootBase = frames[root].registerBase;
    state->frames.clear();
    for (int i = root; i < frameCount; ++i) {
        CallFrame* f = &frames[i];
        TaskFrameSnapshot snap;
        snap.function = f->function;
        snap.chunk = f->chunk;
        snap.ip = f->ip;
        snap.returnRegister = f->returnRegister;
        snap.deferBase = f->deferBase;
        snap.closure = f->closure;
        snap.selfContext = f->selfContext;
        snap.classContext = f->classContext;
        snap.jitReturnSlot = f->jitReturnSlot;
        snap.pendingReturnValue = f->pendingReturnValue;
        snap.hasPendingReturn = f->hasPendingReturn;
        snap.operation = f->operation;
        snap.pendingDefers = f->pendingDefers;
        snap.deferRunActive = f->deferRunActive;
        snap.exceptionDeferFrame = f->exceptionDeferFrame;
        snap.failureDeferFrame = f->failureDeferFrame;
        int count = f->function->localCount + f->function->refCount + 64;
        snap.registers.resize(count);
        for (int k = 0; k < count; ++k) snap.registers[k] = registers[f->registerBase + k];
        for (const auto& h : exceptionHandlers) {
            if (h.frameIndex == i) snap.handlers.push_back({h.ip, h.errReg, h.deferBase, h.silent, h.includeStackDepth});
        }
        snap.yieldRegister = (i == frameCount - 1) ? yieldRegister : -1;
        state->frames.push_back(std::move(snap));
    }
    closeUpvalues(rootBase);
    for (int i = frameCount - 1; i >= root; --i) {
        CallFrame* f = &frames[i];
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= i) exceptionHandlers.pop_back();
        int clearBase = f->registerBase;
        int clearCount = f->function->localCount + f->function->refCount;
        for (int k = 0; k < clearCount; ++k) registers[clearBase + k] = Value::none();
        f->selfContext = Value::none();
        f->classContext = Value::none();
        f->jitReturnSlot = Value::none();
        frameCount--;
    }
    taskYieldValue = yielded;
    taskYielded = true;
}

void VM::restoreTaskFrames(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) return;
    int rootBase = 0;
    if (frameCount > 0) {
        CallFrame* current = &frames[frameCount - 1];
        rootBase = current->registerBase + current->function->localCount + current->function->refCount;
    }
    taskRootDepth = frameCount;
    for (auto& snap : state->frames) {
        if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
        CallFrame& f = frames[frameCount];
        f.function = snap.function;
        f.chunk = snap.chunk;
        f.ip = snap.ip;
        f.registerBase = rootBase;
        f.returnRegister = snap.returnRegister;
        f.closure = snap.closure;
        f.refParamsBase = -1;
        f.deferBase = snap.deferBase;
        f.selfContext = snap.selfContext;
        f.classContext = snap.classContext;
        f.jitReturnSlot = snap.jitReturnSlot;
        f.pendingReturnValue = snap.pendingReturnValue;
        f.hasPendingReturn = snap.hasPendingReturn;
        f.operation = snap.operation;
        f.pendingDefers = snap.pendingDefers;
        f.deferRunActive = snap.deferRunActive;
        f.exceptionDeferFrame = snap.exceptionDeferFrame;
        f.failureDeferFrame = snap.failureDeferFrame;
        int count = static_cast<int>(snap.registers.size());
        for (int k = 0; k < count; ++k) registers[rootBase + k] = snap.registers[k];
        for (const auto& saved : snap.handlers) {
            ExceptionHandler h;
            h.frameIndex = frameCount;
            h.ip = saved.ip;
            h.registerBase = rootBase;
            h.errReg = saved.errReg;
            h.deferBase = saved.deferBase;
            h.silent = saved.silent;
            h.includeStackDepth = saved.includeStackDepth;
            exceptionHandlers.push_back(h);
        }
        rootBase = f.registerBase + f.function->localCount + f.function->refCount;
        frameCount++;
    }
}

Value VM::resumeTask(ObjTask* task, bool send, Value value) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    if (state->done) JC2_THROW(RuntimeError, "task has already finished.");
    (void)send;

    ObjTask* previousTask = runningTask;
    int previousRootDepth = taskRootDepth;
    bool previousYielded = taskYielded;
    Value previousYieldValue = taskYieldValue;
    struct TaskContextRestore {
        VM* vm;
        ObjTask* task;
        int depth;
        bool yielded;
        Value yieldValue;
        ~TaskContextRestore() {
            vm->runningTask = task;
            vm->taskRootDepth = depth;
            vm->taskYielded = yielded;
            vm->taskYieldValue = yieldValue;
        }
    } restoreTaskContext{this, previousTask, previousRootDepth, previousYielded, previousYieldValue};

    taskYielded = false;
    taskYieldValue = Value::none();
    runningTask = task;
    state->running = true;
    struct RunningReset {
        TaskState* state;
        ~RunningReset() { if (state) state->running = false; }
    } runningReset{state};

    // defer 栈按任务隔离：运行中的任务占用 VM::deferStack，挂起任务保存在 state->defers。
    // 切换任务时先把调用者的 defer 栈存回其 TaskState，再装入目标的 defer 栈；
    // 退出时反向恢复。这样嵌套 resume 不会互相偷取或覆盖 defer。
    struct DeferContextRestore {
        VM* vm;
        TaskState* target;
        TaskState* previous;
        DeferContextRestore(VM* v, TaskState* t, TaskState* p) : vm(v), target(t), previous(p) {
            if (previous && previous != target) {
                previous->defers.assign(vm->deferStack.begin(), vm->deferStack.end());
                vm->deferStack.clear();
            }
            vm->deferStack.assign(target->defers.begin(), target->defers.end());
            target->defers.clear();
        }
        ~DeferContextRestore() {
            target->defers.assign(vm->deferStack.begin(), vm->deferStack.end());
            vm->deferStack.clear();
            if (previous && previous != target) {
                vm->deferStack.assign(previous->defers.begin(), previous->defers.end());
                previous->defers.clear();
            }
        }
    };
    TaskState* previousState = previousTask ? static_cast<TaskState*>(previousTask->state) : nullptr;
    DeferContextRestore deferRestore{this, state, previousState};
    Value outcome;
    try {
        if (!state->started) {
            state->started = true;
            if (!state->closure) JC2_THROW(RuntimeError, "Task has no body.");
            Invocation inv;
            inv.fnIdx = state->closure->compiledFnIndex;
            inv.closure = state->closure;
            inv.sink.kind = ReturnSink::Kind::Value;
            state->closure = nullptr;
            int depth = pushInvocationFrame(inv);
            taskRootDepth = depth;
            outcome = run(depth);
        } else {
            restoreTaskFrames(task);
            if (!state->frames.empty()) {
                int top = static_cast<int>(state->frames.size()) - 1;
                int yreg = state->frames[top].yieldRegister;
                if (yreg >= 0) {
                    CallFrame* f = &frames[frameCount - 1];
                    registers[f->registerBase + yreg] = value;
                }
            }
            outcome = run(taskRootDepth);
        }
    } catch (const ValueException& ex) {
        state->failed = true;
        state->done = true;
        state->error = ex.val;
        state->frames.clear();
        throw;
    } catch (const Jc2Error& ex) {
        state->failed = true;
        state->done = true;
        state->error = Value(ex.what());
        state->frames.clear();
        throw;
    } catch (...) {
        state->failed = true;
        state->done = true;
        state->frames.clear();
        throw;
    }
    if (taskYielded) {
        taskYielded = false;
        return taskYieldValue;
    }
    state->done = true;
    state->result = outcome;
    state->frames.clear();
    return outcome;
}

void VM::cancelTask(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state || state->done || state->failed || state->cancelled) return;
    if (runningTask == task) {
        JC2_THROW(RuntimeError, "cannot cancel a running task from itself.");
    }
    int deferBase = static_cast<int>(deferStack.size());
    for (ObjClosure* closure : state->defers) deferStack.push_back(closure);
    state->defers.clear();
    if (static_cast<size_t>(deferBase) < deferStack.size()) {
        bool prevCanceling = cancelingTask;
        cancelingTask = true;
        try {
            runDefersDownTo(deferBase);
        } catch (...) {
            // Cancellation unwinding suppresses further suspension.
        }
        deferStack.resize(static_cast<size_t>(deferBase));
        cancelingTask = prevCanceling;
    }
    state->cancelled = true;
    state->done = true;
    state->closure = nullptr;
    state->frames.clear();
    state->result = Value::none();
}

Value VM::joinTask(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    while (!state->done && !state->failed && !state->cancelled) {
        resumeTask(task, false, Value::none());
    }
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    return state->result;
}

Value VM::taskIteratorInit(ObjTask* task) {
    ObjList* state = GcHeap::get().allocate<ObjList>();
    state->vec.push_back(Value(task));
    return Value(state);
}

Value VM::taskIteratorNext(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (state->failed) throw ValueException(state->error);
    if (state->done || state->cancelled) return Value::uninit();
    Value out = resumeTask(task, false, Value::none());
    if (state->failed) throw ValueException(state->error);
    if (state->done || state->cancelled) return Value::uninit();
    return out;
}

Value VM::makeIteratorState(const Value& iterObj) {
    Value rooted = iterObj;
    GcValueGuard iterGuard(rooted);
    ObjList* state = GcHeap::get().allocate<ObjList>();
    GcObjGuard stateGuard(state);
    state->vec.push_back(rooted);
    if (iterObj.isInstance() && iterObj.asInstance()->c_nativeNext) {
        state->vec.push_back(Value::none());
    } else {
        auto [nextMethod, nextOwner] = findDunder(iterObj, DUNDER_NEXT);
        if (!nextMethod) JC2_THROW(RuntimeError, "Iterator missing __next__ method.");
        state->vec.push_back(Value(nextMethod));
        state->vec.push_back(Value(nextOwner));
    }
    return Value(state);
}


}  // namespace jc

