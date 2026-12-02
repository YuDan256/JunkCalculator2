extern bool g_showIR;
extern bool g_showHIR;
extern bool g_showMachineCode;
extern bool g_autoDebug;
extern bool g_profile;
extern bool g_enableJit;

#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "jit/runtime/Deoptimization.h"
#include "jit/frontend/BytecodeCFG.h"
#include "jit/frontend/BytecodeToHIR.h"
#include "jit/pass/DeadPhiElimination.h"
#include "jit/pass/ConstantFolding.h"
#include "jit/pass/AlgebraicSimplification.h"
#include "jit/pass/LoopPromotion.h"
#include "jit/pass/CSE.h"
#include "jit/pass/DCE.h"
#include "jit/pass/GCM.h"
#include "jit/pass/InstructionSelector.h"
#include "jit/pass/LivenessAnalysis.h"
#include "jit/pass/LinearScan.h"
#include "jit/backend/CodeEmitter.h"
#include "jit/backend/Disassembler.h"
#include "compiler/IRBuilder.h"
#include "compiler/IROptimizer.h"
#include "compiler/RegisterAllocator.h"
#include "compiler/Emitter.h"
#include "frontend/Highlight.h"
#include "memory/GcHeap.h"
#include "lib/ExtensionBridge.h"
#include <iostream>
#include <sstream>

namespace jc {

uint64_t jc2_jit_call_helper(uint64_t callee_bits, Value* current_regs, uint64_t* arg_bits, uint32_t argc);

void VM::invalidateJIT() {
    // 只清入口指针，不清 ExecutableMemory（否则正在执行的 JIT 代码的内存会被释放）。
    // 旧内存会在重新编译时被新 shared_ptr 覆盖、延迟释放。
    osrEntryPoints.clear();
    jitEntryPoints.clear();
}

static bool isContainerValue(const Value& v) {
    if (!v.isObj()) return false;
    ObjType t = v.asObj()->type;
    return t == ObjType::LIST || t == ObjType::DICT || t == ObjType::SET ||
           t == ObjType::CLOSURE || t == ObjType::CLASS || t == ObjType::INSTANCE ||
           t == ObjType::SUPER_PROXY || t == ObjType::NAMESPACE ||
           t == ObjType::UPVALUE || t == ObjType::TYPE_DEF;
}

void VM::invalidateJITOnContainerReplace(const Value& oldVal, const Value& newVal) {
    if (isContainerValue(oldVal) || isContainerValue(newVal)) {
        invalidateJIT();
    }
}

void VM::compileForOSR(int fnIdx, int loopHeaderIp) {
    auto& fnDef = compiledFunctions[fnIdx];

    bool supported = true;
    for (Instruction inst : fnDef->chunk.code) {
        OpCode op = GET_OPCODE(inst);
        if (op == OpCode::TRY_BEGIN || op == OpCode::DEFER || op == OpCode::RUN_DEFERS ||
            op == OpCode::YIELD || op == OpCode::SPAWN) {
            supported = false;
            break;
        }
    }
    if (!supported) {
        osrEntryPoints[fnIdx][loopHeaderIp] = nullptr;
        return;
    }

    try {
        jit::HIRGraph hirGraph;
        jit::HIRBuilder hirBuilder(&hirGraph, fnDef->localCount + fnDef->refCount, jit::DeoptRegistry::get().allocateBailoutIdBase());
        jit::BytecodeToHIR converter(fnDef->chunk, hirBuilder, fnDef->localCount + fnDef->refCount);
        converter.setOSRMode(loopHeaderIp);
        converter.build();
        if (g_showHIR) {
            std::cout << "--- OSR HIR Graph (Unoptimized) ---\n";
            hirGraph.printDOT(std::cout);
        }

        // --- Mid-level Optimizations (Phase 11 & 12) ---
        jit::DeadPhiElimination(hirGraph, hirBuilder).run();
        jit::ConstantFolding(hirGraph, hirBuilder).run();
        jit::AlgebraicSimplification(hirGraph, hirBuilder).run();
        jit::LoopPromotion(hirGraph).run();
        jit::CommonSubexpressionElimination(hirGraph, hirBuilder).run();
        jit::DeadCodeElimination(hirGraph, hirBuilder).run();

        if (g_showHIR) {
            std::cout << "--- OSR HIR Graph (Optimized) ---\n";
            hirGraph.printDOT(std::cout);
        }

        jit::LIRGraph lirGraph;
        jit::LIRBuilder lirBuilder(&lirGraph);
        jit::GCM gcm(hirGraph, lirGraph);
        gcm.schedule();

        jit::InstructionSelector selector(gcm, hirGraph, lirGraph, lirBuilder);
        selector.select();

        jit::LivenessAnalyzer liveness(lirGraph);
        liveness.analyze();

        jit::LinearScanAllocator allocator(lirGraph, liveness);
        allocator.allocate();

        jit::MacroAssembler masm;
        jit::CodeEmitter emitter(lirGraph, masm, reinterpret_cast<void*>(jit::jc2_jit_deoptimize), reinterpret_cast<void**>(&globalsDataPtr), reinterpret_cast<void*>(jc2_jit_call_helper));

        emitter.emit(allocator.getStackSize(), true); // ★ Step 81: 触发 OSR Prologue
        masm.emitConstantPool();

        auto mem = std::make_shared<jit::ExecutableMemory>();
        masm.finalize(*mem);

        if (g_showMachineCode) {
            std::cout << "--- OSR Machine Code [fn=" << fnDef->name << " osrIp=" << loopHeaderIp << "] (Size: " << mem->size() << " bytes) ---\n";
            const uint8_t* code = mem->get();
            jit::disassemble(code, mem->size(), std::cout);
            std::cout << "\n";
        }

        osrCompiledCode[fnIdx][loopHeaderIp] = mem;
        osrEntryPoints[fnIdx][loopHeaderIp] = mem->get();
        if (g_profile) {
            std::cout << "[JIT] OSR Compilation successful for loop header IP: " << loopHeaderIp << "\n";
        }
    } catch (const std::exception& e) {
        if (g_profile) std::cout << "[JIT] OSR Compilation failed: " << e.what() << "\n";
        // OSR 编译失败，回退到解释器，并标记不再尝试编译
        osrEntryPoints[fnIdx][loopHeaderIp] = nullptr;
    } catch (...) {
        if (g_profile) std::cout << "[JIT] OSR Compilation failed with unknown error.\n";
        osrEntryPoints[fnIdx][loopHeaderIp] = nullptr;
    }
}

void VM::profileFrameStart(CallFrame* frame) {
    if (frame->function) {
        CompiledFunction* fn = const_cast<CompiledFunction*>(frame->function);
        fn->callCount++;
        if (fn->callCount == 50) {
            // 延迟收集 (Warm-up Profiling): 清除前 50 次的早期类型污染
            std::memset(fn->chunk.typeFeedback.data(), 0, fn->chunk.typeFeedback.size());
        } else if (fn->callCount >= 1000 && frame->closure) {
            int fnIdx = frame->closure->compiledFnIndex;
            // 触发 JIT 编译 (Tier 2)
            if (g_enableJit && !scriptCanSuspend && jitEntryPoints.find(fnIdx) == jitEntryPoints.end()) {
                bool supported = true;
                for (Instruction inst : fn->chunk.code) {
                    OpCode op = GET_OPCODE(inst);
                    // ★ 带 TAIL_CALL 的函数不参与 JIT：HIR 目前把 TAIL_CALL 当普通调用，
                    //   深尾递归会在宿主栈上递归，反而绕过了帧复用（解释器路径才是真 TCO）。
                    if (op == OpCode::TRY_BEGIN || op == OpCode::DEFER || op == OpCode::RUN_DEFERS || op == OpCode::TAIL_CALL ||
                        op == OpCode::YIELD || op == OpCode::SPAWN) {
                        supported = false;
                        break;
                    }
                }
                if (!supported) {
                    jitEntryPoints[fnIdx] = nullptr;
                    return;
                }
                try {
                    jit::HIRGraph hirGraph;
                    jit::HIRBuilder hirBuilder(&hirGraph, fn->localCount + fn->refCount, jit::DeoptRegistry::get().allocateBailoutIdBase());
                    jit::BytecodeToHIR converter(fn->chunk, hirBuilder, fn->localCount + fn->refCount);
                    converter.build();

                    if (g_showHIR) {
                        std::cout << "--- Tier 2 HIR Graph (Unoptimized) ---\n";
                        hirGraph.printDOT(std::cout);
                    }

                    // --- Mid-level Optimizations (Phase 11 & 12) ---
                    jit::DeadPhiElimination(hirGraph, hirBuilder).run();
                    jit::ConstantFolding(hirGraph, hirBuilder).run();
                    jit::AlgebraicSimplification(hirGraph, hirBuilder).run();
                    jit::LoopPromotion(hirGraph).run();
                    jit::CommonSubexpressionElimination(hirGraph, hirBuilder).run();
                    jit::DeadCodeElimination(hirGraph, hirBuilder).run();

                    if (g_showHIR) {
                        std::cout << "--- Tier 2 HIR Graph (Optimized) ---\n";
                        hirGraph.printDOT(std::cout);
                    }

                    jit::LIRGraph lirGraph;
                    jit::LIRBuilder lirBuilder(&lirGraph);
                    jit::GCM gcm(hirGraph, lirGraph);
                    gcm.schedule();

                    jit::InstructionSelector selector(gcm, hirGraph, lirGraph, lirBuilder);
                    selector.select();

                    jit::LivenessAnalyzer liveness(lirGraph);
                    liveness.analyze();

                    jit::LinearScanAllocator allocator(lirGraph, liveness);
                    allocator.allocate();

                    jit::MacroAssembler masm;
                    jit::CodeEmitter emitter(lirGraph, masm, reinterpret_cast<void*>(jit::jc2_jit_deoptimize), reinterpret_cast<void**>(&globalsDataPtr), reinterpret_cast<void*>(jc2_jit_call_helper));

                    emitter.emit(allocator.getStackSize());
                    masm.emitConstantPool();

                    auto mem = std::make_shared<jit::ExecutableMemory>();
                    masm.finalize(*mem);

                    if (g_showMachineCode) {
                        std::cout << "--- Tier 2 Machine Code (Size: " << mem->size() << " bytes) ---\n";
                        const uint8_t* code = mem->get();
                        jit::disassemble(code, mem->size(), std::cout);
                        std::cout << "\n";
                    }

                    jitCompiledCode[fnIdx] = mem;
                    jitEntryPoints[fnIdx] = mem->get();
                    if (g_profile) std::cout << "[JIT] Tier 2 Compilation successful for function '" << fn->name << "'\n";
                } catch (const std::exception& e) {
                    if (g_profile) std::cout << "[JIT] Tier 2 Compilation failed for function '" << fn->name << "': " << e.what() << "\n";
                    // JIT 编译失败，回退到解释器，并标记不再尝试编译
                    jitEntryPoints[fnIdx] = nullptr;
                }
            }
        }
    }

    if (!g_profile) return;
    frame->startTime = std::chrono::steady_clock::now();
    frame->childTimeMs = 0.0;
    frame->instructionCount = 0;
    frame->profileAccumMs = 0.0;
}

void VM::profilePauseTaskFrames() {
    if (!g_profile) return;
    auto now = std::chrono::steady_clock::now();
    for (int i = taskRootDepth; i < frameCount; ++i) {
        CallFrame& f = frames[i];
        if (!f.function) continue;
        f.profileAccumMs += std::chrono::duration<double, std::milli>(now - f.startTime).count();
        f.startTime = now;
    }
}

void VM::profileResumeTaskFrames() {
    if (!g_profile) return;
    auto now = std::chrono::steady_clock::now();
    for (int i = taskRootDepth; i < frameCount; ++i) {
        frames[i].startTime = now;
    }
}

void VM::profileDroppedTaskFrames(TaskState* state) {
    if (!g_profile || !state || state->frames.empty()) return;
    auto& snapshots = state->frames;
    // 挂起时每帧已暂停，父帧的 childTimeMs 还未包含子帧活跃时间。
    for (size_t i = 1; i < snapshots.size(); ++i) {
        if (snapshots[i].function) {
            snapshots[i - 1].childTimeMs += snapshots[i].profileAccumMs;
        }
    }
    for (size_t i = 0; i < snapshots.size(); ++i) {
        auto& snap = snapshots[i];
        if (!snap.function) continue;
        std::string fnName = snap.function->name;
        if (i == 0 && !state->name.empty()) fnName = state->name;
        double elapsed = snap.profileAccumMs;
        auto& record = profileData[fnName];
        record.callCount++;
        record.totalTimeMs += elapsed;
        record.selfTimeMs += elapsed - snap.childTimeMs;
        record.instructionCount += snap.instructionCount;
    }
}

void VM::profileBeginRun() {
    if (!g_profile) return;
    profileWallStart = std::chrono::steady_clock::now();
    profileWallStarted = true;
}

void VM::profileFrameEnd(CallFrame* frame) {
    if (!g_profile) return;
    auto endTime = std::chrono::steady_clock::now();
    double elapsed = frame->profileAccumMs +
        std::chrono::duration<double, std::milli>(endTime - frame->startTime).count();
    frame->profileAccumMs = 0.0;
    std::string fnName = frame->function ? frame->function->name : "<unknown>";
    if (runningTask && taskRootDepth >= 0 && frame == &frames[taskRootDepth]) {
        auto* taskState = static_cast<TaskState*>(runningTask->state);
        if (taskState && !taskState->name.empty()) fnName = taskState->name;
    }
    auto& record = profileData[fnName];
    record.callCount++;
    record.totalTimeMs += elapsed;
    record.selfTimeMs += (elapsed - frame->childTimeMs);
    record.instructionCount += frame->instructionCount;
    if (frame > &frames[taskRootDepth]) {
        (frame - 1)->childTimeMs += elapsed;
    }
}

void VM::printProfileInfo() {
    if (!g_profile || (profileData.empty() && !profileWallStarted)) return;
    std::cout << "\n" << jc::col(jc::Ansi::BRIGHT_CYAN) << "=== Profiler Results ===" << jc::col(jc::Ansi::RESET) << "\n";
    if (profileWallStarted) {
        double wallMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - profileWallStart).count();
        std::cout << "Total wall time: " << std::fixed << std::setprecision(3)
                  << (wallMs / 1000.0) << " s (" << wallMs << " ms)\n";
    }
    std::cout << std::left << std::setw(30) << "Function"
              << std::right << std::setw(10) << "Calls"
              << std::setw(15) << "Insts"
              << std::setw(15) << "Total(ms)"
              << std::setw(15) << "Self(ms)" << "\n";
    std::cout << std::string(85, '-') << "\n";

    std::vector<std::pair<std::string, ProfileRecord>> sortedData(profileData.begin(), profileData.end());
    std::sort(sortedData.begin(), sortedData.end(), [](const auto& a, const auto& b) {
        return a.second.selfTimeMs > b.second.selfTimeMs;
    });

    for (const auto& [name, record] : sortedData) {
        std::string dispName = name;
        if (dispName.length() > 28) dispName = dispName.substr(0, 25) + "...";
        std::cout << std::left << std::setw(30) << dispName
                  << std::right << std::setw(10) << record.callCount
                  << std::setw(15) << record.instructionCount
                  << std::setw(15) << std::fixed << std::setprecision(3) << record.totalTimeMs
                  << std::setw(15) << std::fixed << std::setprecision(3) << record.selfTimeMs << "\n";
    }
    std::cout << std::string(85, '-') << "\n";
}

VM::VM() {
    activeVM = this;
    GcHeap::get().isInitializing = true;
    registers = new Value[MAX_REGISTERS];
    frames = new CallFrame[MAX_FRAMES];
    globalsDataPtr = globals.data();

    GcHeap::get().markExtraCallback = [](Obj* obj) {
        if (obj->type == ObjType::TASK) {
            auto* t = static_cast<ObjTask*>(obj);
            auto* state = static_cast<TaskState*>(t->state);
            if (!state) return;
            if (state->closure) GcHeap::get().markObj(state->closure);
            for (auto& frame : state->frames) {
                if (frame.closure) GcHeap::get().markObj(frame.closure);
                GcHeap::get().markValue(frame.selfContext);
                GcHeap::get().markValue(frame.classContext);
                GcHeap::get().markValue(frame.jitReturnSlot);
                if (frame.operation && frame.operation->mark) frame.operation->mark();
                for (auto& v : frame.registers) GcHeap::get().markValue(v);
            }
            for (ObjClosure* closure : state->defers) GcHeap::get().markObj(closure);
            for (auto& ref : state->refBindings) {
                if (ref.upval) GcHeap::get().markObj(ref.upval);
            }
            GcHeap::get().markValue(state->result);
            GcHeap::get().markValue(state->error);
            if (state->waitTarget) GcHeap::get().markObj(state->waitTarget);
            if (state->resumeWaiter) GcHeap::get().markObj(state->resumeWaiter);
            GcHeap::get().markValue(state->waitResult);
            GcHeap::get().markValue(state->pendingSend);
        }
    };

    GcHeap::get().markCallback = [this]() {
        // 每轮 GC 重建 finalize 查找缓存（见 VM.h 的 finalizerClassCache 注释）
        finalizerClassCache.clear();
        // ★ 停机时把 chunk 常量也当根：正常执行中它们由活动帧的 chunk 标记；shutdown 里
        //   清完寄存器/帧后再跑最后一轮 GC 时没有活动帧，常量引用的对象会被释放，随后
        //   compiledFunctions.clear() 析构这些 Value 就会对已释放内存 releaseObj
        //   （实测 --jit 跑整套测试偶发 0xC0000005）。停机时多标记一轮，代价可忽略。
        if (shuttingDown) {
            for (auto& fn : compiledFunctions) {
                for (auto& v : fn->chunk.constants) GcHeap::get().markValue(v);
                for (auto& ic : fn->chunk.inlineCaches) {
                    if (ic.cachedMethod) GcHeap::get().markObj(ic.cachedMethod);
                    if (ic.cachedClass) GcHeap::get().markObj(ic.cachedClass);
                }
            }
        }
        for (size_t i = 0; i < globals.size(); ++i) {
            GcHeap::get().markValue(globals[i]);
        }

        int maxReg = 0;
        for (int i = 0; i < frameCount; ++i) {
            CallFrame& f = frames[i];
            GcHeap::get().markValue(f.selfContext);
            GcHeap::get().markValue(f.classContext);
            GcHeap::get().markValue(f.jitReturnSlot);
            if (f.continuationOwner) GcHeap::get().markObj(f.continuationOwner);
            if (f.continuationSpread) GcHeap::get().markObj(f.continuationSpread);
            if (f.closure) GcHeap::get().markObj(f.closure);
            if (f.chunk) {
                for (auto& v : f.chunk->constants) GcHeap::get().markValue(v);
                for (auto& ic : f.chunk->inlineCaches) {
                    if (ic.cachedMethod) GcHeap::get().markObj(ic.cachedMethod);
                    if (ic.cachedClass) GcHeap::get().markObj(ic.cachedClass);
                }
            }

            int frameEnd = f.registerBase + f.function->localCount + f.function->refCount;
            if (frameEnd > maxReg) maxReg = frameEnd;
        }
        for (int i = 0; i < maxReg; ++i) {
            GcHeap::get().markValue(registers[i]);
        }

        if (pendingFrameBase >= 0 && pendingFrameCount > 0) {
            for (int i = 0; i < pendingFrameCount; ++i) {
                GcHeap::get().markValue(registers[pendingFrameBase + i]);
            }
        }

        ObjUpVal* uv = openUpvalues;
        while (uv) {
            GcHeap::get().markObj(uv);
            uv = uv->nextOpen;
        }

        for (auto& pr : pendingCallRefs) {
            GcHeap::get().markObj(pr.upval);
        }

        for (auto* closure : deferStack) {
            GcHeap::get().markObj(closure);
        }
        for (int i = 0; i < frameCount; ++i) {
            if (frames[i].operation && frames[i].operation->mark) frames[i].operation->mark();
        }
        if (pendingExceptionUnwind.active) {
            GcHeap::get().markValue(pendingExceptionUnwind.error);
        }
        if (taskFailureActive) GcHeap::get().markValue(taskFailureError);

        for (auto& [k, v] : builtinClosures) {
            GcHeap::get().markValue(v);
        }

        for (auto& [k, v] : builtinValues) {
            GcHeap::get().markValue(v);
        }
        if (listProto) GcHeap::get().markObj(listProto);
        if (taskProto) GcHeap::get().markObj(taskProto);
        if (dictProto) GcHeap::get().markObj(dictProto);
        if (instanceProto) GcHeap::get().markObj(instanceProto);
        if (namespaceProto) GcHeap::get().markObj(namespaceProto);
        if (classProto) GcHeap::get().markObj(classProto);
        if (setProto) GcHeap::get().markObj(setProto);
        if (stringProto) GcHeap::get().markObj(stringProto);
        if (matrixProto) GcHeap::get().markObj(matrixProto);

        for (auto& v : helpers::nativeSelfStack) GcHeap::get().markValue(v);
        for (auto& v : helpers::nativeClassStack) GcHeap::get().markValue(v);
        for (auto& v : jc::nativeTempRefs) GcHeap::get().markValue(v);

        // One-shot INVOKE override survives between the __getattr__ frame return
        // and the retried INVOKE opcode; it must be a GC root in that window.
        if (hasOverrideInvoke) {
            GcHeap::get().markValue(overrideInvokeValue);
            if (overrideInvokeOwner) GcHeap::get().markObj(overrideInvokeOwner);
        }

        for (auto& fn : compiledFunctions) {
            if (fn) {
                for (auto& v : fn->chunk.constants) GcHeap::get().markValue(v);
                for (auto& ic : fn->chunk.inlineCaches) {
                    if (ic.cachedMethod) GcHeap::get().markObj(ic.cachedMethod);
                    if (ic.cachedClass) GcHeap::get().markObj(ic.cachedClass);
                }
            }
        }
    };

    GcHeap::get().sweepCallback = []() {
        for (auto it = g_internedStrings.begin(); it != g_internedStrings.end(); ) {
            if (!it->second->isMarked) {
                it = g_internedStrings.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_internedTypes.begin(); it != g_internedTypes.end(); ) {
            if (!it->second->isMarked) {
                it = g_internedTypes.erase(it);
            } else {
                ++it;
            }
        }
    };

    GcHeap::get().hasFinalizerCallback = [this](Obj* obj) -> bool {
        if (obj->type != ObjType::INSTANCE) return false;
        ObjInstance* inst = static_cast<ObjInstance*>(obj);
        if (inst->is_finalized) return false;
        ObjClass* cls = inst->classDef;
        if (!cls) return false;
        // 同一类的多个不可达实例共用一次查找结果（缓存每轮 GC 重建，不会陈旧）
        bool has = false;
        auto it = finalizerClassCache.find(cls);
        if (it != finalizerClassCache.end()) {
            has = it->second;
        } else {
            has = cls->findFinalizeUp() != nullptr;
            finalizerClassCache.emplace(cls, has);
        }
        if (has) {
            inst->is_finalized = true;
            return true;
        }
        return false;
    };

    GcHeap::get().executeFinalizerCallback = [this](Obj* obj) {
        if (obj->type != ObjType::INSTANCE) return;
        ObjInstance* inst = static_cast<ObjInstance*>(obj);
        if (!inst->classDef) return;
        ObjClass* owner = nullptr;
        ObjClosure* delMethod = inst->classDef->findFinalizeUp(&owner);
        if (delMethod) {
            try {
                NonSuspendableScope scope(this, "finalize()");
                callDunder(Value(inst), delMethod, owner, {});
            } catch (const std::exception& e) {
                std::cerr << jc::col(jc::Ansi::RED) << "Exception ignored in finalize: " << e.what() << jc::col(jc::Ansi::RESET) << "\n";
            } catch (...) {
                std::cerr << jc::col(jc::Ansi::RED) << "Unknown exception ignored in finalize" << jc::col(jc::Ansi::RESET) << "\n";
            }
        }
    };

    auto makeType = [](BuiltinType bt) {
        return Value(internType({bt}));
    };
    builtinValues["any"] = makeType(BuiltinType::ANY);
    builtinValues["never"] = Value(internType({}));
    builtinValues["int"] = makeType(BuiltinType::INT);
    builtinValues["float"] = makeType(BuiltinType::FLOAT);
    builtinValues["real"] = Value(internType({BuiltinType::INT, BuiltinType::FLOAT, BuiltinType::FRACTION, BuiltinType::BOOL}));
    builtinValues["number"] = Value(internType({BuiltinType::INT, BuiltinType::FLOAT, BuiltinType::FRACTION, BuiltinType::COMPLEX, BuiltinType::BOOL}));
    builtinValues["exact"] = Value(internType({BuiltinType::INT, BuiltinType::FRACTION, BuiltinType::SYMBOLIC, BuiltinType::BOOL}));
    builtinValues["string"] = makeType(BuiltinType::STRING);
    builtinValues["bool"] = makeType(BuiltinType::BOOL);
    builtinValues["none_type"] = makeType(BuiltinType::NONE_TYPE);
    builtinValues["list"] = makeType(BuiltinType::LIST);
    builtinValues["dict"] = makeType(BuiltinType::DICT);
    builtinValues["set"] = makeType(BuiltinType::SET);
    builtinValues["fraction"] = makeType(BuiltinType::FRACTION);
    builtinValues["complex"] = makeType(BuiltinType::COMPLEX);
    builtinValues["symbolic"] = makeType(BuiltinType::SYMBOLIC);
    builtinValues["realmatrix"] = makeType(BuiltinType::REALMAT);
    builtinValues["complexmatrix"] = makeType(BuiltinType::COMPLEXMAT);
    builtinValues["symmatrix"] = makeType(BuiltinType::SYMMAT);
    builtinValues["matrix"] = Value(internType({BuiltinType::REALMAT, BuiltinType::COMPLEXMAT, BuiltinType::SYMMAT}));
    builtinValues["function"] = makeType(BuiltinType::FUNC);
    builtinValues["class_type"] = makeType(BuiltinType::CLASS);
    builtinValues["instance"] = makeType(BuiltinType::INSTANCE);
    builtinValues["namespace_type"] = makeType(BuiltinType::NAMESPACE);
    builtinValues["type"] = makeType(BuiltinType::TYPE_DEF);
    builtinValues["slice"] = makeType(BuiltinType::SLICE);
    builtinValues["task"] = makeType(BuiltinType::TASK);

    // ===== 可调用类型的转换回调（call/invoke 直接调用，不再查同名函数）=====
    {
        auto evalIfSym = [this](Value v) -> Value {
            if (v.isSymbolic() && symbolicNumericEvaluator) {
                Value evaluated = symbolicNumericEvaluator(v);
                if (!evaluated.isSymbolic()) return evaluated;
            }
            return v;
        };
        auto bind = [this](const std::string& name, std::set<int> arity, std::vector<std::string> params,
                           std::function<Value(const std::vector<Value>&)> fn,
                           std::string restName = "", std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0) {
            ObjTypeDef* td = static_cast<ObjTypeDef*>(builtinValues[name].asObj());
            td->converter = std::move(fn);
            td->converterArity = std::move(arity);
            td->converterParamNames = std::move(params);
            td->converterRestName = std::move(restName);
            td->converterKwargNames = std::move(kwargNames);
            td->converterKwargsName = std::move(kwargsName);
            td->converterKwargDefaultCount = kwargDefaultCount;
        };

        bind("int", {1}, {"x"}, [this, evalIfSym](const std::vector<Value>& args) -> Value {
            Value val = evalIfSym(args[0]);
            // 1×1 矩阵 → 取元素降维
            if (val.isObjType(ObjType::REAL_MATRIX)) {
                const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "int() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "int() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            }
            // 截断取整（向零方向）
            if (val.isObjType(ObjType::BIGINT) || val.isInt32())
                return val;
            if (val.isObjType(ObjType::FRACTION)) {
                const auto& f = static_cast<ObjFraction*>(val.asObj())->frac;
                return Value(f.getNum() / f.getDen());
            }
            if (val.isComplex()) {
                const auto& c = val.asComplex();
                if (!Tol::isEq(c.imag, 0.0))
                    JC2_THROW(TypeError, "Cannot convert complex with nonzero imaginary part to int.");
                return Value(BigInt(static_cast<int64_t>(std::trunc(c.real))));
            }
            if (val.isFloat()) {
                double v = val.asFloatRaw();
                if (!std::isfinite(v))
                    JC2_THROW(TypeError, "Cannot convert non-finite value to int.");
                return Value(BigInt(static_cast<int64_t>(std::trunc(v))));
            }
            if (val.isString()) {
                std::string s = val.asString();
                size_t start = s.find_first_not_of(" \t\r\n");
                if (start != std::string::npos) {
                    size_t end = s.find_last_not_of(" \t\r\n");
                    std::string trimmed = s.substr(start, end - start + 1);
                    int radix = 10;
                    bool neg = false;
                    size_t p = 0;
                    if (trimmed[0] == '-' || trimmed[0] == '+') {
                        neg = (trimmed[0] == '-');
                        p = 1;
                    }
                    if (trimmed.size() > p + 1 && trimmed[p] == '0') {
                        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(trimmed[p + 1])));
                        if (c == 'x') { radix = 16; p += 2; }
                        else if (c == 'b') { radix = 2; p += 2; }
                        else if (c == 'o') { radix = 8; p += 2; }
                    }
                    try {
                        if (radix != 10) {
                            std::string numPart = trimmed.substr(p);
                            if (numPart.empty()) JC2_THROW(ValueError, "empty");
                            BigInt res = BaseNum::fromString(numPart, radix).getValue();
                            return Value(neg ? -res : res);
                        }
                        return Value(BigInt(trimmed));
                    } catch (...) {}
                }
                JC2_THROW(TypeError, "Cannot parse '" + val.asString() + "' as integer.");
            }
            if (val.isSymbolic()) {
                JC2_THROW(TypeError, "Cannot convert a symbolic expression with free variables to int; substitute values first.");
            }
            return Value(val.asBigInt());
        });

        bind("float", {1}, {"x"}, [this, evalIfSym](const std::vector<Value>& args) -> Value {
            Value val = evalIfSym(args[0]);
            // 1×1 矩阵 → 取元素降维
            if (val.isObjType(ObjType::REAL_MATRIX)) {
                const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "double() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "double() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            }
            if (val.isString()) {
                std::string s = val.asString();
                size_t start = s.find_first_not_of(" \t\r\n");
                if (start != std::string::npos) {
                    size_t end = s.find_last_not_of(" \t\r\n");
                    std::string trimmed = s.substr(start, end - start + 1);
                    int radix = 10;
                    bool neg = false;
                    size_t p = 0;
                    if (!trimmed.empty() && (trimmed[0] == '-' || trimmed[0] == '+')) {
                        neg = (trimmed[0] == '-');
                        p = 1;
                    }
                    if (trimmed.size() > p + 1 && trimmed[p] == '0') {
                        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(trimmed[p + 1])));
                        if (c == 'x') { radix = 16; p += 2; }
                        else if (c == 'b') { radix = 2; p += 2; }
                        else if (c == 'o') { radix = 8; p += 2; }
                    }
                    try {
                        if (radix != 10) {
                            std::string numPart = trimmed.substr(p);
                            if (numPart.empty()) JC2_THROW(ValueError, "empty");
                            BigInt res = BaseNum::fromString(numPart, radix).getValue();
                            double result = res.toFloat();
                            return Value(neg ? -result : result);
                        }
                        size_t parsed = 0;
                        double result = std::stod(trimmed, &parsed);
                        if (parsed == trimmed.size()) return Value(result);
                    } catch (...) {}
                }
                JC2_THROW(TypeError, "Cannot parse '" + val.asString() + "' as float.");
            }
            if (val.isComplex()) {
                const auto& c = val.asComplex();
                if (!Tol::isEq(c.imag, 0.0))
                    JC2_THROW(TypeError, "Cannot convert complex with nonzero imaginary part to double.");
                return Value(c.real);
            }
            if (val.isSymbolic()) {
                JC2_THROW(TypeError, "Cannot convert a symbolic expression with free variables to float; substitute values first.");
            }
            return Value(val.asFloat());
        });

        bind("complex", {1, 2}, {"real", "imag"}, [this, evalIfSym](const std::vector<Value>& args) -> Value {
            if (args.size() == 1) {
                Value val = evalIfSym(args[0]);
                // 1×1 矩阵 → 取元素降维
                if (val.isObjType(ObjType::REAL_MATRIX)) {
                    const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                    if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "complex() only accepts a 1x1 matrix.");
                    val = Value(m(0, 0));
                } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                    const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                    if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "complex() only accepts a 1x1 matrix.");
                    val = Value(m(0, 0));
                }
                if (val.isComplex())
                    return val;
                return Value(Complex(val.asFloat(), 0.0));
            }
            return Value(Complex(evalIfSym(args[0]).asFloat(), evalIfSym(args[1]).asFloat()));
        });

        bind("bool", {1}, {"x"}, [this](const std::vector<Value>& args) -> Value {
            return Value(evaluateTruthiness(args[0]));
        });

        bind("string", {1}, {"x"}, [this](const std::vector<Value>& args) -> Value {
            if (args[0].isInstance()) {
                auto [d, owner] = findDunder(args[0], DUNDER_STR);
                if (d) return callDunder(args[0], d, owner, {});
            }
            if (args[0].isString()) return args[0];
            std::ostringstream oss; oss << args[0]; return Value(oss.str());
        });

        bind("list", {}, {}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rest_list]
            const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
            ObjList* L = GcHeap::get().allocate<ObjList>(); GcObjGuard guard(L);
            for (const auto& a : items) L->vec.push_back(a);
            return Value(L);
        }, "elements");

        bind("dict", {}, {}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rest_list]
            const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
            if (items.size() % 2 != 0) JC2_THROW(RuntimeError, "dict() expects even number of arguments.");
            ObjDict* d = GcHeap::get().allocate<ObjDict>();
            GcObjGuard guard(d);
            for (size_t i = 0; i < items.size(); i += 2) {
                // 重复键按"末值生效"合并：与字面量、d[k]=v、dict+dict 的语义一致。
                // 曾经直接写 keyMap[k]=size 再 elements.push_back，键已存在时 setIndex
                // 静默早退，值却照样入表，留下一个不被索引、却被 GC 标记的死槽。
                d->set(items[i], items[i + 1]);
            }
            return Value(d);
        }, "pairs");

        bind("set", {}, {}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rest_list]
            const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
            ObjSet* s = GcHeap::get().allocate<ObjSet>();
            GcObjGuard guard(s);
            for (const auto& a : items) {
                s->keys.insert(a);
            }
            return Value(s);
        }, "elements");

        bind("symmatrix", {}, {"rows", "cols"}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rows, cols, rest_list]
            int r = static_cast<int>(std::round(args[0].asFloat()));
            int c = static_cast<int>(std::round(args[1].asFloat()));
            if (r <= 0 || c <= 0)
                JC2_THROW(RuntimeError, "symmatrix() dimensions must be positive.");
            const std::vector<Value>& items = static_cast<ObjList*>(args[2].asObj())->vec;
            if (items.empty())
                return Value(SymMatrix(r, c));
            int total = r * c;
            if (static_cast<int>(items.size()) != total)
                JC2_THROW(RuntimeError, "symmatrix() element count mismatch: "
                    "expected " + std::to_string(total) + ", got " +
                    std::to_string(items.size()) + ".");
            // items 按行给出；构造收存储序（列优先）
            std::vector<SymExpr> flat;
            flat.reserve(total);
            for (int col = 0; col < c; ++col)
                for (int row = 0; row < r; ++row)
                    flat.push_back(items[row * c + col].asSymbolic());
            return Value(SymMatrix(r, c, flat));
        }, "elements");

        bind("slice", {0, 1, 2, 3}, {"start", "end", "step"}, [](const std::vector<Value>& args) -> Value {
            auto checkArg = [](const Value& v, const std::string& name) -> int {
                if (v.isNone()) return ObjSlice::SLICE_NONE;
                if (!v.isNumber() && !v.isBigInt()) {
                    JC2_THROW(TypeError, "slice " + name + " must be a number or none.");
                }
                int64_t val64 = 0;
                if (v.isInt32()) {
                    val64 = v.asInt32();
                } else if (v.isFloat()) {
                    val64 = static_cast<int64_t>(std::round(v.asFloat()));
                } else {
                    try {
                        val64 = v.asBigInt().toInt64();
                    } catch (...) {
                        JC2_THROW(ValueError, "slice " + name + " absolute value exceeds 2^31-1.");
                    }
                }
                if (val64 > 2147483647LL || val64 < -2147483647LL) {
                    JC2_THROW(ValueError, "slice " + name + " absolute value exceeds 2^31-1.");
                }
                return static_cast<int>(val64);
            };
            int start = args.size() > 0 ? checkArg(args[0], "start") : ObjSlice::SLICE_NONE;
            int end = args.size() > 1 ? checkArg(args[1], "end") : ObjSlice::SLICE_NONE;
            int step = args.size() > 2 ? checkArg(args[2], "step") : ObjSlice::SLICE_NONE;
            ObjSlice* sliceObj = GcHeap::get().allocate<ObjSlice>();
            sliceObj->start = start;
            sliceObj->end = end;
            sliceObj->step = step;
            return Value(sliceObj);
        });

        bind("matrix", {}, {"rows", "cols"}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rows, cols, rest_list]
            int r = static_cast<int>(std::round(args[0].asFloat()));
            int c = static_cast<int>(std::round(args[1].asFloat()));
            if (r <= 0 || c <= 0)
                JC2_THROW(RuntimeError, "matrix() dimensions must be positive.");
            const std::vector<Value>& items = static_cast<ObjList*>(args[2].asObj())->vec;
            if (items.empty())
                return Value(RealMatrix(r, c));
            int total = r * c;
            if (static_cast<int>(items.size()) != total)
                JC2_THROW(RuntimeError, "matrix() element count mismatch: "
                    "expected " + std::to_string(total) + ", got " +
                    std::to_string(items.size()) + ".");
            bool hasSymbolic = false;
            bool hasComplex = false;
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].isSymbolic()) hasSymbolic = true;
                else if (items[i].isComplex()) hasComplex = true;
            }
            // items 按行给出；构造收存储序（列优先）
            if (hasSymbolic) {
                std::vector<SymExpr> flat;
                flat.reserve(total);
                for (int col = 0; col < c; ++col)
                    for (int row = 0; row < r; ++row)
                        flat.push_back(items[row * c + col].asSymbolic());
                return Value(SymMatrix(r, c, flat));
            }
            if (hasComplex) {
                std::vector<Complex> flat;
                flat.reserve(total);
                for (int col = 0; col < c; ++col)
                    for (int row = 0; row < r; ++row)
                        flat.push_back(items[row * c + col].asComplex());
                return Value(ComplexMatrix(r, c, flat));
            }
            std::vector<double> flat;
            flat.reserve(total);
            for (int col = 0; col < c; ++col)
                for (int row = 0; row < r; ++row)
                    flat.push_back(items[row * c + col].asFloat());
            return Value(RealMatrix(r, c, flat));
        }, "elements");
    }

    listProto = GcHeap::get().allocate<ObjClass>();
    listProto->name = "List";
    taskProto = GcHeap::get().allocate<ObjClass>();
    taskProto->name = "Task";
    dictProto = GcHeap::get().allocate<ObjClass>();
    dictProto->name = "Dict";
    setProto = GcHeap::get().allocate<ObjClass>();
    setProto->name = "Set";
    stringProto = GcHeap::get().allocate<ObjClass>();
    stringProto->name = "String";
    matrixProto = GcHeap::get().allocate<ObjClass>();
    matrixProto->name = "Matrix";
    instanceProto = GcHeap::get().allocate<ObjClass>();
    instanceProto->name = "Instance";
    namespaceProto = GcHeap::get().allocate<ObjClass>();
    namespaceProto->name = "Namespace";
    classProto = GcHeap::get().allocate<ObjClass>();
    classProto->name = "Class";

    nativeBuiltins["__dbg_reg"] = [this](const std::vector<Value>& args) -> Value {
        if (!currentDebuggerFrame) JC2_THROW(RuntimeError, "Debugger not active.");
        int reg = static_cast<int>(args[0].asFloat());
        CallFrame* frame = currentDebuggerFrame;
        int maxRegs = frame->function ? (frame->function->localCount + frame->function->refCount) : 0;
        if (reg >= 0 && reg < maxRegs) {
            int locals = frame->function ? frame->function->localCount : 0;
            return (reg < locals) ? registers[frame->registerBase + reg] : registers[frame->refParamsBase + (reg - locals)];
        }
        JC2_THROW(RuntimeError, "Register " + std::to_string(reg) + " out of bounds (0.." + std::to_string(maxRegs - 1) + ").");
    };
    builtinParamNames["__dbg_reg"] = {"reg"};
    builtinDefaultCount["__dbg_reg"] = 0;

    nativeBuiltins["__dbg_type_feedback"] = [this](const std::vector<Value>& args) -> Value {
        if (args.empty() || !args[0].isFunctionClosure()) JC2_THROW(TypeError, "Expected a function.");
        ObjClosure* closure = args[0].asFunction();
        if (!closure->isBytecode()) JC2_THROW(TypeError, "Expected a bytecode function.");
        auto& fnDef = compiledFunctions[closure->compiledFnIndex];
        ObjList* list = GcHeap::get().allocate<ObjList>();
        for (uint8_t fb : fnDef->chunk.typeFeedback) {
            list->vec.push_back(Value::fromInt32(fb));
        }
        return Value(list);
    };
    builtinParamNames["__dbg_type_feedback"] = {"fn"};
    builtinDefaultCount["__dbg_type_feedback"] = 0;

    nativeBuiltins["__dbg_is_jitted"] = [this](const std::vector<Value>& args) -> Value {
        if (args.empty() || !args[0].isFunctionClosure()) return Value(false);
        ObjClosure* closure = args[0].asFunction();
        if (!closure->isBytecode()) return Value(false);
        return Value(getJitEntryPoint(closure->compiledFnIndex) != nullptr);
    };
    builtinParamNames["__dbg_is_jitted"] = {"fn"};
    builtinDefaultCount["__dbg_is_jitted"] = 0;
}

VM::~VM() {
    delete[] registers;
    delete[] frames;
}

void VM::triggerDebugger() {
    g_autoDebug = true;
    std::cout << jc::col(jc::Ansi::BRIGHT_YELLOW) << "=== Breakpoint Hit ===" << jc::col(jc::Ansi::RESET) << "\n";
}



}  // namespace jc
