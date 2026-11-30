#ifndef JC2_VM_INTERNAL_VM_INTERNAL_H
#define JC2_VM_INTERNAL_VM_INTERNAL_H

#include <cstddef>
#include <cstdint>

#include "vm/VM.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef IN
#undef CONST
#undef DELETE
#undef ERROR
#undef VOID
#endif

namespace jc {

#if defined(_WIN32)
// ★ JIT 调用是宿主栈递归：进入前检查原生栈余量，余量不足就退回解释器（帧数组执行），
//   否则深层递归会把原生栈耗尽，表现为 0xC0000005 而不是 CallFrame stack overflow。
inline bool hasNativeStackHeadroom(size_t marginBytes = 256 * 1024) {
    char probe = 0;
    uintptr_t sp = reinterpret_cast<uintptr_t>(&probe);
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    uintptr_t limit = reinterpret_cast<uintptr_t>(tib->StackLimit);
    return sp > limit && (sp - limit) > marginBytes;
}
#endif

// 判断值是否是 Exception（含子类）的实例（trait 组合也算）
inline bool isExceptionInstance(const Value& v) {
    if (!v.isInstance()) return false;
    ObjClass* exceptionClass = VM::activeVM ? VM::activeVM->exceptionClass : nullptr;
    if (!exceptionClass) return false;
    return v.asInstance()->classDef->conformsTo(exceptionClass);
}

// ★ 迭代结束信号：`__next__` 抛出的 StopIteration 被迭代协议当"到头了"吃掉，
//   不当错误往外冒（docs/OOP_MODEL_DESIGN.md §2.1.1 / data/documentation.json 的 __next__）
inline bool isStopIteration(const Value& v) {
    ObjClass* cls = err::StopIterationClass;
    if (v.isClass()) {
        auto* c = static_cast<ObjClass*>(v.asObj());
        return c == cls || c->name == "StopIteration" || (cls && c->conformsTo(cls));
    }
    if (!cls || !v.isInstance()) return false;
    return v.asInstance()->classDef->conformsTo(cls);
}
inline bool isStopIteration(const Jc2Error& e) {
    return e.errorClass && err::StopIterationClass && e.errorClass == err::StopIterationClass;
}

// 构造期的字段初始化与析构期 finalize 都不具备可挂起的执行上下文：进入这些
// 作用域时禁止任务让出，违反者会得到明确错误而不是静默丢数据。
struct NonSuspendableScope {
    VM* vm;
    const char* prev;
    NonSuspendableScope(VM* v, const char* ctx) : vm(v), prev(v->nonSuspendableContext) {
        ++vm->nonSuspendableDepth;
        vm->nonSuspendableContext = ctx;
    }
    ~NonSuspendableScope() {
        --vm->nonSuspendableDepth;
        vm->nonSuspendableContext = prev;
    }
};

}  // namespace jc

#endif  // JC2_VM_INTERNAL_VM_INTERNAL_H
