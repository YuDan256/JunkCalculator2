#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmIndexSet.h"
#include "vm/internal/JitCalloutMacros.h"
#include "vm/internal/JitRuntime.h"
#include "lib/ExtensionBridge.h"
#include "memory/GcHeap.h"
#include <iostream>

namespace jc {

uint64_t jc2_jit_arith_add(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_ADD); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RADD); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs + rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_sub(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_SUB); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RSUB); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs - rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_mul(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_MUL); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RMUL); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs * rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_div(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_DIV); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RDIV); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs / rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_idiv(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_IDIV); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RIDIV); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = idivide(lhs, rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_mod(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_MOD); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RMOD); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs % rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_pow(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_POW); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RPOW); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs ^ rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_ldiv(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_LDIV); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RLDIV); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = ldivide(lhs, rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_and(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_BITAND); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RBITAND); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs & rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_or(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_BITOR); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RBITOR); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs | rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_xor(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_BITXOR); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RBITXOR); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = bitXor(lhs, rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_shl(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_LSHIFT); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RLSHIFT); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs << rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_shr(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_RSHIFT); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RRSHIFT); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs >> rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_unary_unm(uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(val_bits);
    Value res;
    if (val.isInstance()) { auto [meth, owner] = vm->findDunder(val, DUNDER_NEG); if (meth) { res = vm->callDunder(val, meth, owner, {}); goto done; } }
    res = -val;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_unary_bnot(uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(val_bits);
    Value res;
    if (val.isInstance()) { auto [meth, owner] = vm->findDunder(val, DUNDER_BITNOT); if (meth) { res = vm->callDunder(val, meth, owner, {}); goto done; } }
    res = ~val;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res = Value(vm->compareValues(lhs, rhs));
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_eq(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__eq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__eq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
    res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) == 0) : Value(Value::equals(lhs, rhs));
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_neq(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__neq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__eq__"); if (meth) { res = Value(!vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__neq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__eq__"); if (meth) { res = Value(!vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
    res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) != 0) : Value(!Value::equals(lhs, rhs));
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_lt(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__lt__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__gt__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) < 0) : Value(lhs < rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_le(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(lhs, "__le__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; }
        auto [methLt, ownerLt] = vm->findDunder(lhs, "__lt__");
        if (methLt) {
            if (vm->evaluateTruthiness(vm->callDunder(lhs, methLt, ownerLt, {rhs}))) { res = Value(true); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(lhs, "__eq__");
            if (methEq) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, methEq, ownerEq, {rhs}))); goto done; }
        }
    }
    if (rhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(rhs, "__ge__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; }
        auto [methGt, ownerGt] = vm->findDunder(rhs, "__gt__");
        if (methGt) {
            if (vm->evaluateTruthiness(vm->callDunder(rhs, methGt, ownerGt, {lhs}))) { res = Value(true); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(rhs, "__eq__");
            if (methEq) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, methEq, ownerEq, {lhs}))); goto done; }
        }
    }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) <= 0) : Value(lhs <= rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_gt(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(lhs, "__gt__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; }
        auto [methLt, ownerLt] = vm->findDunder(lhs, "__lt__");
        if (methLt) {
            if (vm->evaluateTruthiness(vm->callDunder(lhs, methLt, ownerLt, {rhs}))) { res = Value(false); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(lhs, "__eq__");
            if (methEq) { res = Value(!vm->evaluateTruthiness(vm->callDunder(lhs, methEq, ownerEq, {rhs}))); goto done; }
        }
    }
    if (rhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(rhs, "__lt__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; }
        auto [methGt, ownerGt] = vm->findDunder(rhs, "__gt__");
        if (methGt) {
            if (vm->evaluateTruthiness(vm->callDunder(rhs, methGt, ownerGt, {lhs}))) { res = Value(false); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(rhs, "__eq__");
            if (methEq) { res = Value(!vm->evaluateTruthiness(vm->callDunder(rhs, methEq, ownerEq, {lhs}))); goto done; }
        }
    }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) > 0) : Value(lhs > rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_ge(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(lhs, "__ge__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; }
        auto [methLt, ownerLt] = vm->findDunder(lhs, "__lt__");
        if (methLt) { res = Value(!vm->evaluateTruthiness(vm->callDunder(lhs, methLt, ownerLt, {rhs}))); goto done; }
    }
    if (rhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(rhs, "__le__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; }
        auto [methGt, ownerGt] = vm->findDunder(rhs, "__gt__");
        if (methGt) { res = Value(!vm->evaluateTruthiness(vm->callDunder(rhs, methGt, ownerGt, {lhs}))); goto done; }
    }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) >= 0) : Value(lhs >= rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

// ★ jc2_jit_closure 走「变参 callout」约定：首形参 values 是 CodeEmitter 压栈的值
//   数组（只在 numValues > 0 时走这条约定，真正的实参改走 rdx/r8）。少了这个形参，
//   rcx 会被当成 fnIdx —— 任何"捕获了局部变量"的闭包在 JIT 下都会以
//   InternalError: Invalid function index 崩掉。
//   values[] 的布局（与 BytecodeToHIR 的 CLOSURE 严格对应）：
//     [0 .. P-1] 参数类型；[P] 返回类型；[P+1 ..] 捕获的局部 upvalue（保活用）。
//   参数类型与返回类型必须从这里取，不能按寄存器号回读帧槽 —— 现代 JIT callout
//   不做全量写回，HIR 局部值不会落到帧槽上。

}  // namespace jc

