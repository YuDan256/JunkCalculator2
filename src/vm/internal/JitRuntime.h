#ifndef JC2_VM_INTERNAL_JIT_RUNTIME_H
#define JC2_VM_INTERNAL_JIT_RUNTIME_H

#include <cstdint>

#include "jit/runtime/Deoptimization.h"
#include "memory/Value.h"

namespace jc {

inline bool jc2_jit_value_is_instance(uint64_t bits) {
    return Value::fromRawBits(bits).isInstance();
}

// ★ 这些 callout 会执行脚本 dunder；操作数是实例时请求去优化，交解释器重放该指令。
inline uint64_t jc2_jit_deopt_to_interpreter() {
    jit::g_jit_operation_deopt = 1;
    return 0;
}

}  // namespace jc

#endif  // JC2_VM_INTERNAL_JIT_RUNTIME_H
