#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/internal/PathUtils.h"
#include "frontend/Highlight.h"
#include "memory/GcHeap.h"

namespace jc {

void VM::runDefersDownTo(int targetBase, Value* currentException) {
    while (static_cast<int>(deferStack.size()) > targetBase) {
        ObjClosure* closure = deferStack.back();
        deferStack.pop_back();
        try {
            callVMFunction(closure->compiledFnIndex, {}, closure, Value::none(), Value::none());
        } catch (const ValueException& ex) {
            if (currentException) {
                Value deferEx = wrapException(nullptr, "Exception", ex.val);
                auto inst = currentException->asInstance();
                if (inst) {
                    if (inst->ownHas("suppressed")) {Value suppList = *inst->ownGet("suppressed");
                        if (suppList.isObjType(ObjType::LIST)) {
                            static_cast<ObjList*>(suppList.asObj())->vec.push_back(deferEx);
                        }}

                }
            } else {
                throw;
            }
        } catch (const std::exception& ex) {
            if (currentException) {
                Value deferEx = wrapException(nullptr, "Exception", Value(ex.what()));
                auto inst = currentException->asInstance();
                if (inst) {
                    if (inst->ownHas("suppressed")) {Value suppList = *inst->ownGet("suppressed");
                        if (suppList.isObjType(ObjType::LIST)) {
                            static_cast<ObjList*>(suppList.asObj())->vec.push_back(deferEx);
                        }}

                }
            } else {
                throw;
            }
        } catch (...) {
            if (currentException) {
                Value deferEx = wrapException(nullptr, "Exception", Value("Unknown Error in defer"));
                auto inst = currentException->asInstance();
                if (inst) {
                    if (inst->ownHas("suppressed")) {Value suppList = *inst->ownGet("suppressed");
                        if (suppList.isObjType(ObjType::LIST)) {
                            static_cast<ObjList*>(suppList.asObj())->vec.push_back(deferEx);
                        }}

                }
            } else {
                throw;
            }
        }
    }
}


bool VM::canSilentUnwind() const {
    if (exceptionHandlers.empty()) return false;
    const ExceptionHandler& h = exceptionHandlers.back();
    return h.silent && h.frameIndex == frameCount - 1;
}

bool jc::silentUnwindActive() {
    return VM::activeVM && VM::activeVM->canSilentUnwind();
}

bool VM::scheduleTaskFailureDefer(const Value& error) {
    if (!runningTask || taskFailureActive || pendingExceptionUnwind.active) return false;
    if (frameCount <= taskRootDepth) return false;
    if (deferStack.size() <= static_cast<size_t>(frames[taskRootDepth].deferBase)) return false;
    taskFailureActive = true;
    taskFailureError = error;
    return continueTaskFailureDefer();
}

bool VM::continueTaskFailureDefer() {
    if (!runningTask || !taskFailureActive) return false;
    int base = frames[taskRootDepth].deferBase;
    if (deferStack.size() <= static_cast<size_t>(base)) {
        taskFailureActive = false;
        Value err = taskFailureError;
        taskFailureError = Value::none();
        throw ValueException(err);
    }
    ObjClosure* closure = deferStack.back();
    deferStack.pop_back();
    Invocation inv;
    inv.fnIdx = closure->compiledFnIndex;
    inv.closure = closure;
    inv.sink.kind = ReturnSink::Kind::Value;
    int depth = pushInvocationFrame(inv);
    frames[depth].returnRegister = -1;
    frames[depth].failureDeferFrame = true;
    return true;
}

bool VM::scheduleExceptionDefer() {
    if (!pendingExceptionUnwind.active) return false;
    const ExceptionHandler& h = pendingExceptionUnwind.handler;
    if (deferStack.size() <= static_cast<size_t>(h.deferBase)) return false;
    ObjClosure* closure = deferStack.back();
    deferStack.pop_back();
    Invocation inv;
    inv.fnIdx = closure->compiledFnIndex;
    inv.closure = closure;
    inv.sink.kind = ReturnSink::Kind::Value;
    int depth = pushInvocationFrame(inv);
    frames[depth].returnRegister = -1;
    frames[depth].exceptionDeferFrame = true;
    return true;
}

void VM::finishExceptionUnwind() {
    if (!pendingExceptionUnwind.active) return;
    ExceptionHandler handler = pendingExceptionUnwind.handler;
    Value err = pendingExceptionUnwind.error;
    pendingExceptionUnwind.active = false;
    pendingExceptionUnwind.error = Value::none();
    while (frameCount > handler.frameIndex + 1) {
        CallFrame* f = &frames[frameCount - 1];
        profileFrameEnd(f);
        int clearBase = f->registerBase;
        int clearCount = f->function->localCount + f->function->refCount;
        for (int i = 0; i < clearCount; ++i) registers[clearBase + i] = Value::none();
        f->selfContext = Value::none();
        f->classContext = Value::none();
        f->jitReturnSlot = Value::none();
        f->closure = nullptr;
        f->refParamsBase = -1;
        f->operation.reset();
        frameCount--;
    }
    // An exception aborts any native operation that owned a continuation.
    // The popped frames may still be referenced by the fixed frame array.
    pendingCallRefs.clear();
    if (includeNamespaceStack.size() > handler.includeStackDepth) {
        includeNamespaceStack.resize(handler.includeStackDepth);
    }
    CallFrame* frame = &frames[frameCount - 1];
    // 异常展开到注册处理器的这一帧时，该帧挂起的键查找已经中断，不能再被主循环
    // 恢复执行；否则 catch 块会先把那次查找跑完，而不是执行异常处理。
    frame->operation.reset();
    frame->operationResult.reset();
    frame->ip = handler.ip;
    frame->registerBase = handler.registerBase;
    closeUpvalues(frame->registerBase + frame->function->localCount);
    registers[frame->registerBase + handler.errReg] = err;
}

bool VM::suppressDeferException(const Value& error) {
    if (!pendingExceptionUnwind.active) return false;
    int target = -1;
    for (int i = frameCount - 1; i >= 0; --i) {
        if (frames[i].exceptionDeferFrame) { target = i; break; }
    }
    if (target < 0) return false;
    Value wrapped = wrapException(nullptr, "Exception", error);
    auto inst = pendingExceptionUnwind.error.asInstance();
    auto thrown = wrapped.asInstance();
    if (inst && thrown && inst->ownHas("suppressed")) {
        Value listVal = *inst->ownGetMut("suppressed");
        if (listVal.isObjType(ObjType::LIST)) {
            static_cast<ObjList*>(listVal.asObj())->vec.push_back(wrapped);
        }
    }
    frameCount = target;
    if (scheduleExceptionDefer()) return true;
    finishExceptionUnwind();
    return true;
}

bool VM::handleExceptionUnwind(Value* errValPtr) {
    if (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= currentTargetFrameDepth) {
        auto handler = exceptionHandlers.back();
        exceptionHandlers.pop_back();
        pendingExceptionUnwind.active = true;
        pendingExceptionUnwind.error = *errValPtr;
        pendingExceptionUnwind.handler = handler;
        if (scheduleExceptionDefer()) return true;
        finishExceptionUnwind();
        return true;
    }
    return false;
}
Value VM::wrapException(ObjClass* errorClass, const char* typeName, Value val) {
    if (isExceptionInstance(val)) {
        auto inst = val.asInstance();
        if (inst->ownHas("traceback")) {Value tbVal = *inst->ownGetMut("traceback");
            if (tbVal.isString() && tbVal.asString().empty()) {
                *inst->ownGetMut("traceback") = Value(buildStackTrace());
            }}

        return val;
    }
    
    ObjClass* cls = errorClass ? errorClass : exceptionClass;
    if (!cls) return val;
    
    ObjInstance* inst = GcHeap::get().allocate<ObjInstance>();
    inst->classDef = cls;
    {
        Value instVal(inst);
        GcValueGuard guard(instVal);
        snapshotMembers(cls, instVal);   // ★ 构造快照（§2.4）
    }
    
    if (val.isString()) {
        std::string msgStr = val.asString();
        if (msgStr.find("[Line ") == 0) {
            size_t c = msgStr.find("] ");
            if (c != std::string::npos) {
                msgStr = msgStr.substr(c + 2);
                val = Value(msgStr);
            }
        }
    }
    
    // type 字段：运行时错误用类名，兜底（编译期/内部错误）用 typeName
    const char* tn = errorClass ? errorClass->name.c_str() : (typeName ? typeName : "Exception");
    inst->ownPut("type", Value(std::string(tn)), false, false);
    inst->ownPut("message", val, false, false);
    inst->ownPut("traceback", Value(buildStackTrace()), false, false);
    inst->ownPut("suppressed", Value(GcHeap::get().allocate<ObjList>()), false, false);
    
    return Value(inst);
}

std::string VM::formatException(const Value& errVal) {
    if (isExceptionInstance(errVal)) {
        auto [dunderStr, owner] = findDunder(errVal, "__str__");
        if (dunderStr) {
            try {
                return callDunder(errVal, dunderStr, owner, {}).asString();
            } catch (...) {}
        }
    }
    return errVal.isString() ? errVal.asString() : errVal.toRepr();
}

std::string VM::buildStackTrace() const {
    struct FrameLine {
        std::string text;
        std::string key;
        int count = 1;
    };
    std::vector<FrameLine> lines;
    lines.reserve(static_cast<size_t>(frameCount));

    for (int i = frameCount - 1; i >= 0; --i) {
        const CallFrame& f = frames[i];
        int line = (f.ip > 0 && f.ip <= static_cast<int>(f.chunk->lines.size())) ? f.chunk->lines[f.ip - 1] : 0;
        std::string fnName = f.function ? f.function->name : "<unknown>";
        bool isScriptFrame = (fnName == "<script>" || fnName == "<eval>");
        if (isScriptFrame) {
            std::string srcFile = f.function ? f.function->sourceFile : "";
            if (srcFile.empty()) fnName = "REPL";
            else {
                try { fnName = from_path(to_path(srcFile).filename()); }
                catch (...) { fnName = srcFile; }
            }
        }

        std::string text = "  at [Line " + std::to_string(line) + "] in " + fnName;
        if (!isScriptFrame) text += "()";
        std::string key = std::to_string(line) + "\x1f" + fnName + "\x1f" + (isScriptFrame ? "S" : "F");
        if (!lines.empty() && lines.back().key == key) {
            ++lines.back().count;
        } else {
            lines.push_back({std::move(text), std::move(key), 1});
        }
    }

    std::ostringstream oss;
    oss << jc::col(jc::Ansi::GRAY) << "\nTraceback (most recent call last):\n";
    for (const auto& line : lines) {
        oss << line.text;
        if (line.count > 1) {
            oss << " (repeated " << line.count << " times)";
        }
        oss << "\n";
    }
    oss << jc::col(jc::Ansi::RESET);
    return oss.str();
}


}  // namespace jc

