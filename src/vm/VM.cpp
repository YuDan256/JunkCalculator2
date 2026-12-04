#define _CRT_SECURE_NO_WARNINGS
#include "VM.h"
#include "HelpRouter.h"
#include "../memory/GcHeap.h"
#include "../memory/MatrixBuild.h"
#include "../frontend/Utf8.h"
#include "../frontend/Lexer.h"
#include "../frontend/Parser.h"
#include "../lib/ExtensionBridge.h"
#include "../frontend/Highlight.h"
#include "../compiler/IRBuilder.h"
#include "../compiler/IROptimizer.h"
#include "../compiler/RegisterAllocator.h"
#include "../compiler/Emitter.h"
#include "EngineInterrupt.h"
#include "BytecodeSerializer.h"
#include "internal/DunderNames.h"
#include "internal/JitRuntime.h"
#include "internal/VmInternal.h"
#include "internal/ClassTrait.h"
#include "internal/PathUtils.h"
#include "internal/PackageHelpers.h"
#include "ops/KeyLookup.h"
#include "../jit/runtime/Deoptimization.h"
#include "../jit/frontend/BytecodeCFG.h"
#include "../jit/frontend/BytecodeToHIR.h"
#include "../jit/pass/DeadPhiElimination.h"
#include "../jit/pass/ConstantFolding.h"
#include "../jit/pass/AlgebraicSimplification.h"
#include "../jit/pass/LoopPromotion.h"
#include "../jit/pass/CSE.h"
#include "../jit/pass/DCE.h"
#include "../jit/pass/GCM.h"
#include "../jit/pass/InstructionSelector.h"
#include "../jit/pass/LivenessAnalysis.h"
#include "../jit/pass/LinearScan.h"
#include "../jit/backend/CodeEmitter.h"
#include "../jit/backend/Disassembler.h"
#include <stdexcept>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace jc {

void ObjTask::clear() {
    auto* st = static_cast<TaskState*>(state);
    if (!st) return;
    if (VM::activeVM) {
        VM::activeVM->releaseTaskFrames(st->context);
        VM::activeVM->releaseTaskArena(st->context);
    }
    delete st->context;
    st->context = nullptr;
    delete st;
    state = nullptr;
}

std::string ObjTask::describe() const {
    auto* s = static_cast<TaskState*>(state);
    if (!s) return "<task (INVALID)>";
    const char* status = "PENDING";
    if (s->cancelled) status = "CANCELLED";
    else if (s->failed) status = "FAILED";
    else if (s->done) status = "DONE";
    else if (s->running) status = "RUNNING";
    else if (s->started) status = "SUSPENDED";

    std::string out = "<task";
    if (!s->name.empty()) {
        out += " '";
        for (char ch : s->name) {
            if (ch == '\\' || ch == '\'') out += '\\';
            out += ch;
        }
        out += "'";
    }
    out += " (";
    out += status;
    out += ")>";
    return out;
}

}  // namespace jc

extern bool g_showIR;
extern bool g_showHIR;
extern bool g_showMachineCode;
extern bool g_autoDebug;
extern bool g_profile;
extern bool g_enableJit;

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>

#undef IN
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
