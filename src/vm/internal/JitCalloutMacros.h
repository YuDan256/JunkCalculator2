#ifndef JC2_VM_INTERNAL_JIT_CALLOUT_MACROS_H
#define JC2_VM_INTERNAL_JIT_CALLOUT_MACROS_H

#include "vm/VM.h"
#include "jit/runtime/Deoptimization.h"

#define JIT_CALLOUT_TRY try {
#define JIT_CALLOUT_CATCH \
    } catch (const ValueException& e) { \
        VM::activeVM->jit_exception_value = e.val; \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    } catch (const Jc2Error& e) { \
        VM::activeVM->jit_exception_value = VM::activeVM->wrapException(e.errorClass, e.typeName, Value(e.message)); \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    } catch (const std::exception& e) { \
        VM::activeVM->jit_exception_value = Value(std::string(e.what())); \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    } catch (...) { \
        VM::activeVM->jit_exception_value = Value("Unknown JIT Exception"); \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    }

#define JIT_CALLOUT_CATCH_VOID \
    } catch (const ValueException& e) { \
        VM::activeVM->jit_exception_value = e.val; \
        jit::g_jit_pending_exception = 1; \
        return; \
    } catch (const Jc2Error& e) { \
        VM::activeVM->jit_exception_value = VM::activeVM->wrapException(e.errorClass, e.typeName, Value(e.message)); \
        jit::g_jit_pending_exception = 1; \
        return; \
    } catch (const std::exception& e) { \
        VM::activeVM->jit_exception_value = Value(std::string(e.what())); \
        jit::g_jit_pending_exception = 1; \
        return; \
    } catch (...) { \
        VM::activeVM->jit_exception_value = Value("Unknown JIT Exception"); \
        jit::g_jit_pending_exception = 1; \
        return; \
    }

#endif  // JC2_VM_INTERNAL_JIT_CALLOUT_MACROS_H

