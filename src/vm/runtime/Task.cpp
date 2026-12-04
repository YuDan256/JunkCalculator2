#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "memory/GcHeap.h"
#ifndef _WIN32
#include <sys/mman.h>
#endif
#ifdef _WIN32
// windows.h comes from VmInternal.h
#else
#include <sys/mman.h>
#endif

extern bool g_profile;

namespace jc {

bool VM::allocateTaskArena(TaskContext* ctx, int capacity) {
    if (!ctx || capacity <= 0) return false;
    if (ctx->arena) return true;
    const size_t reserveBytes = static_cast<size_t>(TASK_ARENA_RESERVE) * sizeof(Value);
#ifdef _WIN32
    void* mem = VirtualAlloc(nullptr, reserveBytes, MEM_RESERVE, PAGE_READWRITE);
    if (!mem) return false;
#else
    void* mem = mmap(nullptr, reserveBytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) return false;
#endif
    ctx->arena = static_cast<Value*>(mem);
    ctx->arenaBase = 0;
    ctx->arenaCapacity = TASK_ARENA_RESERVE;
    ctx->arenaCommitted = 0;
    if (!ensureTaskArena(ctx, capacity)) {
        releaseTaskArena(ctx);
        return false;
    }
    return true;
}

bool VM::ensureTaskArena(TaskContext* ctx, int neededValues) {
    if (!ctx || !ctx->arena) return false;
    if (neededValues <= 0) return true;
    if (neededValues > ctx->arenaCapacity) return false;
    if (neededValues <= ctx->arenaCommitted) return true;
    const int pageValues = 4096 / static_cast<int>(sizeof(Value));
    int committed = ((neededValues + pageValues - 1) / pageValues) * pageValues;
    if (committed > ctx->arenaCapacity) committed = ctx->arenaCapacity;
#ifdef _WIN32
    size_t bytes = static_cast<size_t>(committed - ctx->arenaCommitted) * sizeof(Value);
    void* p = VirtualAlloc(ctx->arena + ctx->arenaCommitted, bytes, MEM_COMMIT, PAGE_READWRITE);
    if (!p) return false;
#endif
    for (int i = ctx->arenaCommitted; i < committed; ++i) {
        ctx->arena[i] = Value::none();
    }
    ctx->arenaCommitted = committed;
    return true;
}

void VM::releaseTaskArena(TaskContext* ctx) {
    if (!ctx || !ctx->arena) return;
    if (ctx->arena == registers) registers = baseRegisters;
#ifdef _WIN32
    VirtualFree(ctx->arena, 0, MEM_RELEASE);
#else
    munmap(ctx->arena, static_cast<size_t>(ctx->arenaCapacity) * sizeof(Value));
#endif
    ctx->arena = nullptr;
    ctx->arenaBase = 0;
    ctx->arenaCapacity = 0;
    ctx->arenaCommitted = 0;
}

bool VM::allocateTaskFrames(TaskContext* ctx, int capacity) {
    if (!ctx || capacity <= 0) return false;
    if (ctx->frames) return true;
    ctx->frames = new CallFrame[capacity];
    ctx->frameCount = 0;
    ctx->frameCapacity = capacity;
    ctx->ownsFrames = true;
    return true;
}

void VM::releaseTaskFrames(TaskContext* ctx) {
    if (!ctx || !ctx->frames) return;
    if (ctx->ownsFrames) delete[] ctx->frames;
    ctx->frames = nullptr;
    ctx->frameCount = 0;
    ctx->frameCapacity = 0;
    ctx->ownsFrames = false;
}

void VM::suspendTask(ObjTask* task, const Value& yielded, int yieldRegister) {
    if (nonSuspendableDepth > 0) {
        JC2_THROW(RuntimeError, std::string("yield is not allowed in ") +
            (nonSuspendableContext ? nonSuspendableContext : "this context") + ".");
    }
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) return;
    auto profileStart = std::chrono::steady_clock::now();
    int root = taskRootDepth;
    int rootBase = frames[root].registerBase;
    profilePauseTaskFrames();
    int snapshotCount = frameCount - root;
    if (static_cast<int>(state->frames.size()) < snapshotCount) {
        state->frames.resize(snapshotCount);
    }
    int totalRegisters = 0;
    for (int i = root; i < frameCount; ++i) {
        totalRegisters += frames[i].function->localCount + frames[i].function->refCount;
    }
    state->registerBlock.resize(totalRegisters);
    int blockOffset = 0;
    for (int i = root; i < frameCount; ++i) {
        CallFrame* f = &frames[i];
        TaskFrameSnapshot& snap = state->frames[i - root];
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
        snap.profileAccumMs = f->profileAccumMs;
        snap.childTimeMs = f->childTimeMs;
        snap.instructionCount = f->instructionCount;
        snap.registerOffset = blockOffset;
        snap.registerCount = f->function->localCount + f->function->refCount;
        for (int k = 0; k < snap.registerCount; ++k) {
            state->registerBlock[snap.registerOffset + k] = registers[f->registerBase + k];
        }
        blockOffset += snap.registerCount;
        snap.handlers.clear();
        for (const auto& h : exceptionHandlers) {
            if (h.frameIndex == i) snap.handlers.push_back({h.ip, h.errReg, h.deferBase, h.silent, h.includeStackDepth});
        }
        snap.yieldRegister = (i == frameCount - 1) ? yieldRegister : -1;
    }
    if (static_cast<int>(state->frames.size()) > snapshotCount) {
        state->frames.resize(snapshotCount);
    }
    state->refBindings.clear();
    for (ObjUpVal* uv = openUpvalues; uv != nullptr; uv = uv->nextOpen) {
        if (uv->isRefBinding && uv->isStackRef && uv->stackIndex >= rootBase) {
            state->refBindings.push_back({ uv, uv->stackIndex - rootBase });
        }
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
    if (g_profile) {
        profiler.addSnapshotTime(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - profileStart).count());
    }
}

void VM::restoreTaskFrames(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) return;
    auto profileStart = std::chrono::steady_clock::now();
    // 任务 arena 是任务私有地址空间：恢复时从该 arena 的基址开始，
    // 不能沿用调用者帧的 registerBase。
    int rootBase = state->context ? state->context->arenaBase : 0;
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
        f.refParamsBase = f.function->refCount > 0
            ? f.registerBase + f.function->localCount : -1;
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
        f.profileAccumMs = snap.profileAccumMs;
        f.childTimeMs = snap.childTimeMs;
        f.instructionCount = snap.instructionCount;
        int count = snap.registerCount;
        for (int k = 0; k < count; ++k) {
            registers[rootBase + k] = state->registerBlock[snap.registerOffset + k];
        }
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
    int taskBase = frames[taskRootDepth].registerBase;
    for (auto& ref : state->refBindings) {
        ObjUpVal* uv = ref.upval;
        if (!uv || uv->location != &uv->closed) continue;
        int newIndex = taskBase + ref.relativeReg;
        uv->location = &registers[newIndex];
        uv->stackIndex = newIndex;
        ObjUpVal* prev = nullptr;
        ObjUpVal* cur = openUpvalues;
        while (cur != nullptr && cur->stackIndex > newIndex) {
            prev = cur;
            cur = cur->nextOpen;
        }
        if (cur == uv) continue;
        uv->nextOpen = cur;
        if (prev) prev->nextOpen = uv;
        else openUpvalues = uv;
    }
    state->refBindings.clear();
    if (g_profile) {
        profiler.addRestoreTime(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - profileStart).count());
    }
    profileResumeTaskFrames();
}

TaskSliceOutcome VM::runTaskSlice(ObjTask* task, bool send, Value value, int destOverride) {
    TaskSliceOutcome result;
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) {
        result.kind = TaskSliceOutcome::Kind::Failed;
        return result;
    }
    if (state->failed) {
        result.kind = TaskSliceOutcome::Kind::Failed;
        result.value = state->error;
        return result;
    }
    if (state->cancelled || state->done) {
        result.kind = TaskSliceOutcome::Kind::Done;
        result.value = state->result;
        return result;
    }

    runningTask = task;
    state->running = true;
    taskSwitchPending = false;
    pendingSwitchTask = nullptr;
    deferStack.assign(state->defers.begin(), state->defers.end());
    state->defers.clear();
    taskYielded = false;
    taskYieldValue = Value::none();

    if (!state->context) state->context = new TaskContext();
    if (!state->context->arena &&
        !allocateTaskArena(state->context, TASK_ARENA_CAPACITY)) {
        JC2_THROW(RuntimeError, "Task arena allocation failed.");
    }
    if (!state->context->frames &&
        !allocateTaskFrames(state->context, MAX_FRAMES)) {
        JC2_THROW(RuntimeError, "Task frame allocation failed.");
    }
    TaskContext* previousContext = activeTaskContext;
    Value* previousRegisters = registers;
    registers = state->context->arena;
    FrameSwitchGuard frameSwitchGuard(this, previousContext, state->context);
    struct RegisterArenaGuard {
        Value*& slot;
        Value* previous;
        ~RegisterArenaGuard() { slot = previous; }
    } registerArenaGuard{registers, previousRegisters};

    bool switched = false;
    Value outcome = Value::none();
    try {
        if (!state->started) {
            state->started = true;
            if (!state->closure) JC2_THROW(RuntimeError, "Task has no body.");
            Invocation inv;
            inv.fnIdx = state->closure->compiledFnIndex;
            inv.closure = state->closure;
            inv.sink.kind = ReturnSink::Kind::Value;
            state->closure = nullptr;
            int rootBase = state->context ? state->context->arenaBase : 0;
            int depth = pushInvocationFrame(inv, rootBase);
            taskRootDepth = depth;
            state->hasPendingSend = false;
            outcome = run(depth);
        } else {
            restoreTaskFrames(task);
            if (state->waitKind != 0 && state->waitResultReady) {
                if (!state->waitThrow) {
                    if (state->waitKind == 4) {
                        if (frameCount > 0) {
                            frames[frameCount - 1].operationResult = state->waitResult;
                        }
                    } else {
                        int dest = state->waitDest >= 0 ? state->waitDest : destOverride;
                        if (dest >= 0 && frameCount > 0) {
                            CallFrame* f = &frames[frameCount - 1];
                            registers[f->registerBase + dest] = state->waitResult;
                        }
                    }
                }
                state->waitKind = 0;
                state->waitTarget = nullptr;
                state->waitDest = -1;
                state->waitResult = Value::none();
                state->waitResultReady = false;
                state->waitThrow = false;
                state->hasPendingSend = false;
            } else {
                if (state->hasPendingSend) {
                    value = state->pendingSend;
                    send = true;
                }
                state->hasPendingSend = false;
                if (send && !state->frames.empty()) {
                    int top = static_cast<int>(state->frames.size()) - 1;
                    int yreg = state->frames[top].yieldRegister;
                    if (yreg >= 0) {
                        CallFrame* f = &frames[frameCount - 1];
                        registers[f->registerBase + yreg] = value;
                    }
                } else if (destOverride >= 0 && frameCount > 0) {
                    CallFrame* f = &frames[frameCount - 1];
                    registers[f->registerBase + destOverride] = value;
                }
            }
            outcome = run(taskRootDepth);
        }
        if (taskSwitchPending) {
            taskSwitchPending = false;
            switched = true;
        }
    } catch (const ValueException& ex) {
        state->failed = true;
        state->done = true;
        if (g_profile) profiler.taskFailed();
        state->refBindings.clear();
        state->error = ex.val;
        state->frames.clear();
        state->registerBlock.clear();
    } catch (const Jc2Error& ex) {
        state->failed = true;
        state->done = true;
        if (g_profile) profiler.taskFailed();
        state->refBindings.clear();
        state->error = Value(ex.what());
        state->frames.clear();
        state->registerBlock.clear();
    } catch (const std::exception& ex) {
        state->failed = true;
        state->done = true;
        if (g_profile) profiler.taskFailed();
        state->refBindings.clear();
        state->error = Value(ex.what());
        state->frames.clear();
        state->registerBlock.clear();
    } catch (...) {
        state->failed = true;
        state->done = true;
        if (g_profile) profiler.taskFailed();
        state->refBindings.clear();
        state->error = Value("Unknown VM Error");
        state->frames.clear();
        state->registerBlock.clear();
    }

    state->defers.assign(deferStack.begin(), deferStack.end());
    deferStack.clear();
    state->running = false;
    runningTask = nullptr;

    if (switched) {
        result.kind = TaskSliceOutcome::Kind::Switched;
        return result;
    }
    if (state->failed) {
        releaseTaskFrames(state->context);
        releaseTaskArena(state->context);
        result.kind = TaskSliceOutcome::Kind::Failed;
        result.value = state->error;
        return result;
    }
    if (taskYielded) {
        taskYielded = false;
        result.kind = TaskSliceOutcome::Kind::Yielded;
        result.value = taskYieldValue;
        taskYieldValue = Value::none();
        return result;
    }
    state->done = true;
    if (g_profile && task != mainTaskRef) profiler.taskDone();
    state->result = outcome;
    releaseTaskFrames(state->context);
    releaseTaskArena(state->context);
    state->frames.clear();
        state->registerBlock.clear();
    state->refBindings.clear();
    result.kind = TaskSliceOutcome::Kind::Done;
    result.value = outcome;
    return result;
}

void VM::suspendTaskForSwitch(ObjTask* task, ObjTask* target, uint8_t kind, int dest, Value send) {
    auto* state = static_cast<TaskState*>(task->state);
    auto* targetState = static_cast<TaskState*>(target->state);
    if (!state || !targetState) JC2_THROW(RuntimeError, "Invalid task state.");
    if (g_profile) profiler.taskSwitch();
    state->waitTarget = target;
    state->waitKind = kind;
    state->waitDest = dest;
    state->waitResultReady = false;
    state->waitThrow = false;
    if (kind == 1) {
        targetState->pendingSend = send;
        targetState->hasPendingSend = true;
    }
    targetState->resumeWaiter = task;
    pendingSwitchTask = task;
    taskSwitchPending = true;
}

Value VM::requestTaskResume(ObjTask* task, Value value) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (task == runningTask) JC2_THROW(RuntimeError, "cannot resume a running task from itself.");
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    if (state->done) JC2_THROW(RuntimeError, "task has already finished.");
    if (state->resumeWaiter) JC2_THROW(RuntimeError, "task is already being resumed.");
    if (currentCallDest < 0) JC2_THROW(RuntimeError, "resume requires a script call site.");
    if (g_profile) profiler.taskResume();
    suspendTaskForSwitch(runningTask, task, 1, currentCallDest, value);
    return Value::none();
}

Value VM::requestTaskJoin(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (task == runningTask) JC2_THROW(RuntimeError, "cannot join a running task from itself.");
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    if (state->done) return state->result;
    if (state->resumeWaiter) JC2_THROW(RuntimeError, "task is already being resumed.");
    if (currentCallDest < 0) JC2_THROW(RuntimeError, "join requires a script call site.");
    if (g_profile) profiler.taskJoin();
    suspendTaskForSwitch(runningTask, task, 2, currentCallDest, Value::none());
    return Value::none();
}

Value VM::requestTaskIterator(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (task == runningTask) JC2_THROW(RuntimeError, "cannot iterate a running task from itself.");
    if (state->failed) throw ValueException(state->error);
    if (state->done || state->cancelled) return Value::uninit();
    if (state->resumeWaiter) JC2_THROW(RuntimeError, "task is already being resumed.");
    if (currentCallDest < 0) JC2_THROW(RuntimeError, "iteration requires a script call site.");
    if (g_profile) profiler.taskResume();
    suspendTaskForSwitch(runningTask, task, 3, currentCallDest, Value::none());
    return Value::none();
}

void VM::requestTaskIteratorOperation(ObjTask* task) {
    if (!task) JC2_THROW(RuntimeError, "Task iterator lost its target.");
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (task == runningTask) JC2_THROW(RuntimeError, "cannot iterate a running task from itself.");
    if (state->failed) throw ValueException(state->error);
    if (state->done || state->cancelled) {
        if (frameCount > 0) frames[frameCount - 1].operationResult = Value::uninit();
        return;
    }
    if (state->resumeWaiter) JC2_THROW(RuntimeError, "task is already being resumed.");
    if (g_profile) profiler.taskResume();
    suspendTaskForSwitch(runningTask, task, 4, -1, Value::none());
}

void VM::wakeTaskWaiter(ObjTask* waiter, Value value, bool throwError) {
    auto* ws = static_cast<TaskState*>(waiter->state);
    if (!ws) JC2_THROW(RuntimeError, "Invalid task state.");
    ws->waitResult = value;
    ws->waitResultReady = true;
    ws->waitThrow = throwError;
}

Value VM::driveTask(ObjTask* entry, bool send, Value value, bool stopOnYield) {
    return driveTaskFrom(entry, entry, send, value, stopOnYield);
}

Value VM::driveTaskFrom(ObjTask* entry, ObjTask* start, bool send, Value value, bool stopOnYield) {
    ObjTask* current = start;
    bool first = true;
    auto driverStart = std::chrono::steady_clock::now();
    double sliceMs = 0.0;
    struct DriverProfileGuard {
        Profiler* profiler;
        std::chrono::steady_clock::time_point start;
        double* sliceMs;
        ~DriverProfileGuard() {
            if (!profiler) return;
            double total = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            double outside = total - *sliceMs;
            if (outside > 0.0) profiler->addTaskDriver(outside);
        }
    } driverGuard{ g_profile ? &profiler : nullptr, driverStart, &sliceMs };
    while (true) {
        auto sliceStart = std::chrono::steady_clock::now();
        TaskSliceOutcome r = runTaskSlice(current, first && send, value, -1);
        if (g_profile) {
            sliceMs += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sliceStart).count();
        }
        first = false;
        value = Value::none();
        auto* st = static_cast<TaskState*>(current->state);

        if (r.kind == TaskSliceOutcome::Kind::Switched) {
            ObjTask* target = st ? st->waitTarget : nullptr;
            if (!target) JC2_THROW(RuntimeError, "task switch lost its target.");
            current = target;
            continue;
        }

        if (r.kind == TaskSliceOutcome::Kind::Yielded) {
            if (current == entry) {
                if (stopOnYield) return r.value;
                continue;
            }
            ObjTask* waiter = st ? st->resumeWaiter : nullptr;
            if (!waiter) JC2_THROW(RuntimeError, "task yielded without a waiter.");
            auto* ws = static_cast<TaskState*>(waiter->state);
            if (ws && ws->waitKind == 2) {
                continue;
            }
            st->resumeWaiter = nullptr;
            wakeTaskWaiter(waiter, r.value, false);
            current = waiter;
            continue;
        }

        if (current == entry) {
            if (st && st->failed) throw ValueException(st->error);
            if (st && st->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
            return st ? st->result : Value::none();
        }

        ObjTask* waiter = st ? st->resumeWaiter : nullptr;
        if (!waiter) {
            if (st && st->failed) throw ValueException(st->error);
            return st ? st->result : Value::none();
        }
        st->resumeWaiter = nullptr;
        auto* ws = static_cast<TaskState*>(waiter->state);
        if (st && st->failed) {
            pendingTaskError.active = true;
            pendingTaskError.isJc2 = false;
            pendingTaskError.value = st->error;
            wakeTaskWaiter(waiter, Value::none(), true);
        } else if (st && st->cancelled) {
            if (ws && (ws->waitKind == 3 || ws->waitKind == 4)) {
                wakeTaskWaiter(waiter, Value::uninit(), false);
            } else {
                pendingTaskError.active = true;
                pendingTaskError.isJc2 = true;
                pendingTaskError.errorClass = err::RuntimeErrorClass;
                pendingTaskError.typeName = "RuntimeError";
                pendingTaskError.message = "task was cancelled.";
                wakeTaskWaiter(waiter, Value::none(), true);
            }
        } else {
            Value delivered = (ws && (ws->waitKind == 3 || ws->waitKind == 4)) ? Value::uninit() : (st ? st->result : Value::none());
            wakeTaskWaiter(waiter, delivered, false);
        }
        current = waiter;
    }
}

Value VM::resumeTask(ObjTask* task, bool send, Value value) {
    return driveTask(task, send, value, true);
}

void VM::cancelTask(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state || state->done || state->failed || state->cancelled) return;
    if (runningTask == task) {
        JC2_THROW(RuntimeError, "cannot cancel a running task from itself.");
    }
    if (cancelingTask) {
        if (!state->cancelQueued) {
            state->cancelQueued = true;
            cancelWork.push_back(task);
        }
        return;
    }

    cancelingTask = true;
    cancelWork.push_back(task);
    while (!cancelWork.empty()) {
        ObjTask* current = cancelWork.back();
        cancelWork.pop_back();
        auto* cs = static_cast<TaskState*>(current->state);
        if (!cs) continue;
        cs->cancelQueued = false;
        if (cs->done || cs->failed || cs->cancelled) continue;

        int deferBase = static_cast<int>(deferStack.size());
        for (ObjClosure* closure : cs->defers) deferStack.push_back(closure);
        cs->defers.clear();
        if (static_cast<size_t>(deferBase) < deferStack.size()) {
            try {
                runDefersDownTo(deferBase);
            } catch (...) {
                // Cancellation unwinding suppresses further suspension.
            }
            deferStack.resize(static_cast<size_t>(deferBase));
        }
        cs->cancelled = true;
        cs->done = true;
        releaseTaskFrames(cs->context);
        releaseTaskArena(cs->context);
        cs->closure = nullptr;
        if (g_profile) profiler.taskCancelled();
        profileDroppedTaskFrames(cs);
        cs->frames.clear();
        cs->registerBlock.clear();
        cs->refBindings.clear();
        cs->result = Value::none();
    }
    cancelingTask = false;
}

Value VM::joinTask(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    if (state->done) return state->result;
    return driveTask(task, false, Value::none(), false);
}

Value VM::taskIteratorInit(ObjTask* task) {
    ObjList* state = GcHeap::get().allocate<ObjList>();
    state->vec.push_back(Value(task));
    return Value(state);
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
