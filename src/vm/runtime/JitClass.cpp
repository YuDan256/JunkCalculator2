#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmIndexSet.h"
#include "vm/internal/JitCalloutMacros.h"
#include "vm/internal/JitRuntime.h"
#include "vm/internal/ClassTrait.h"
#include "lib/ExtensionBridge.h"
#include "memory/GcHeap.h"
#include <iostream>

namespace jc {

uint64_t jc2_jit_closure(uint64_t* values, uint32_t fnIdx, uint32_t registerOffset) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    Value* regs = vm->getRegisters();
    int base = frame->registerBase;

    if (fnIdx >= vm->getCompiledFunctions().size())
        JC2_THROW(InternalError, "Invalid function index.");
    auto& fn = vm->getCompiledFunctions()[fnIdx];
    // values[] 布局：先每个参数的类型（P 个），再返回类型，之后是 isLocal upvalue 的保活值
    const int paramTypeCount = static_cast<int>(fn->paramTypeRegs.size());
    auto closure = GcHeap::get().allocate<ObjClosure>(
        std::vector<std::string>{}, std::vector<bool>{}, fn->name, nullptr
    );
    Value res(closure);
    GcValueGuard closureGuard(res);
    closure->compiledFnIndex = fnIdx;

    if (!fn->upvalues.empty()) {
        // values[] 里各 isLocal upvalue 的值下标（按 fn->upvalues 顺序），
        // 与 BytecodeToHIR 的 CLOSURE 里那个保活循环严格对应。
        std::vector<int> localValIdx(fn->upvalues.size(), -1);
        {
            int k = paramTypeCount + 1;
            for (size_t i = 0; i < fn->upvalues.size(); ++i) {
                if (fn->upvalues[i].isLocal) localValIdx[i] = k++;
            }
        }
        closure->upvalueCount = static_cast<int>(fn->upvalues.size());
        closure->upvalues = new ObjUpVal*[closure->upvalueCount];
        for (int i = 0; i < closure->upvalueCount; ++i) closure->upvalues[i] = nullptr;
        for (int i = 0; i < closure->upvalueCount; ++i) {
            auto& uv = fn->upvalues[i];
            if (uv.isRef) {
                if (uv.isLocal) {
                    if (uv.isRefParam) {
                        closure->upvalues[i] = static_cast<ObjUpVal*>(regs[frame->refParamsBase + uv.index].asObj());
                    } else {
                        closure->upvalues[i] = vm->captureUpvaluePublic(base + registerOffset + uv.index);
                    }
                } else {
                    if (frame->closure && uv.index < frame->closure->upvalueCount)
                        closure->upvalues[i] = frame->closure->upvalues[uv.index];
                    else {
                        auto dummy = GcHeap::get().allocate<ObjUpVal>();
                        dummy->closed = Value::none();
                        dummy->location = &dummy->closed;
                        closure->upvalues[i] = dummy;
                    }
                }
            } else {
                auto dummy = GcHeap::get().allocate<ObjUpVal>();
                if (uv.isExplicitState) {
                    dummy->closed = Value::uninit();
                } else if (uv.isLocal) {
                    if (uv.isRefParam) {
                        dummy->closed = vm->readUpvalue(static_cast<ObjUpVal*>(regs[frame->refParamsBase + uv.index].asObj()));
                    } else {
                        // ★ 从 values[] 取，不能回读帧槽：现代 JIT callout 不做全量写回，
                        //   HIR 局部值不会落到帧槽上，回读拿到的是旧值（捕获到 none）。
                        dummy->closed = Value::fromRawBits(values[localValIdx[i]]);
                    }
                } else {
                    if (frame->closure && uv.index < frame->closure->upvalueCount) {
                        dummy->closed = vm->readUpvalue(frame->closure->upvalues[uv.index]);
                    } else if (uv.isGlobal) {
                        dummy->closed = vm->getGlobalChecked(uv.name);
                    } else {
                        dummy->closed = Value::none();
                    }
                }
                dummy->location = &dummy->closed;
                closure->upvalues[i] = dummy;
            }
        }
        for (int i = 0; i < closure->upvalueCount; ++i) {
            if (!fn->upvalues[i].isRef || !closure->upvalues[i]) continue;
            ObjUpVal* uv = closure->upvalues[i];
            uv->isRefBinding = true;
            if (!uv->isGlobalRef && uv->location != &uv->closed) uv->isStackRef = true;
        }
    }

    int capturedFnIdx = fnIdx;
    Value currentSelf = frame->selfContext;
    Value currentClass = frame->classContext;
    closure->nativeFn = std::make_any<NativeCallable>(
        [vm, capturedFnIdx, closure, currentSelf, currentClass](const std::vector<Value>& args) -> Value {
            Value s = !helpers::nativeSelfStack.empty() ? helpers::nativeSelfStack.back() : currentSelf;
            Value c = !helpers::nativeClassStack.empty() ? helpers::nativeClassStack.back() : currentClass;
            return vm->callVMFunction(capturedFnIdx, args, closure, s, c);
        }
    );

    closure->paramNames = fn->paramNames;
    closure->isRef = fn->paramIsRef;
    closure->isConst = fn->paramIsConst;
    int defaultLimit = fn->maxArity;
    for (int j = fn->arity; j < defaultLimit; ++j) {
        closure->defaultValues.push_back(Value::uninit());
    }
    closure->restName = fn->restName;
    closure->kwargNames = fn->kwargNames;
    closure->kwargIsRef = fn->kwargIsRef;
    closure->kwargIsConst = fn->kwargIsConst;
    closure->kwargHasDefault = fn->kwargHasDefault;
    closure->kwargsName = fn->kwargsName;
    closure->owner_class = frame->closure ? frame->closure->owner_class : nullptr;

    // ★ 参数类型 / 返回类型从 values[] 取，不回读帧槽。
    //   values[] 布局见 BytecodeToHIR 的 CLOSURE：先每个参数的类型、再返回类型，
    //   之后才是 upvalue 的保活值。现代 JIT callout 不做全量写回（只按 StackMap
    //   保活），HIR 局部值根本不会落到帧槽上，按寄存器号回读必然拿到旧值。
    if (paramTypeCount > 0) {
        closure->paramTypesCount = paramTypeCount;
        closure->paramTypes = new Value[paramTypeCount];
        for (int i = 0; i < paramTypeCount; ++i) {
            closure->paramTypes[i] = Value::fromRawBits(values[i]);
        }
    }
    closure->returnType = Value::fromRawBits(values[paramTypeCount]);

    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

// ============================================================================
// 补全：缺失 opcode 的 callout（复用解释器逻辑）
// ============================================================================

uint64_t jc2_jit_list_init() {
    JIT_CALLOUT_TRY
    Value res = Value(GcHeap::get().allocate<ObjList>());
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_list_append(uint64_t list_bits, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    Value listVal = Value::fromRawBits(list_bits);
    Value val = Value::fromRawBits(val_bits);
    if (listVal.isObjType(ObjType::LIST)) {
        if (val.isSpread()) {
            auto* sp = static_cast<ObjSpread*>(val.asObj());
            if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in list literal.");
            helpers::spreadPositional(sp->value, static_cast<ObjList*>(listVal.asObj())->mut());
        } else {
            static_cast<ObjList*>(listVal.asObj())->mut().push_back(val);
        }
    } else {
        JC2_THROW(RuntimeError, "LIST_APPEND target is not a list.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_set_init() {
    JIT_CALLOUT_TRY
    Value res = Value(GcHeap::get().allocate<ObjSet>());
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_append(uint64_t set_bits, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    Value setVal = Value::fromRawBits(set_bits);
    Value val = Value::fromRawBits(val_bits);
    if (setVal.isObjType(ObjType::SET)) {
        if (val.isSpread()) {
            auto* sp = static_cast<ObjSpread*>(val.asObj());
            if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in set literal.");
            std::vector<Value> spreadValues;
            helpers::spreadPositional(sp->value, spreadValues);
            for (const auto& item : spreadValues) static_cast<ObjSet*>(setVal.asObj())->add(item);
        } else {
            static_cast<ObjSet*>(setVal.asObj())->add(val);
        }
    } else {
        JC2_THROW(RuntimeError, "SET_APPEND target is not a set.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_matrix_comp_init() {
    JIT_CALLOUT_TRY
    ObjList* acc = GcHeap::get().allocate<ObjList>();
    Value res(acc);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_make_spread(uint64_t val_bits, uint32_t isKeyword) {
    JIT_CALLOUT_TRY
    ObjSpread* sp = GcHeap::get().allocate<ObjSpread>();
    Value res(sp);
    GcValueGuard guard(res);
    sp->value = Value::fromRawBits(val_bits);
    sp->isKeyword = (isKeyword != 0);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_stringify(uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value v = Value::fromRawBits(val_bits);
    Value res;
    if (v.isString()) {
        res = v;
    } else {
        auto [d, owner] = vm->findDunder(v, DUNDER_STR);
        if (d) {
            res = vm->callDunder(v, d, owner, {});
        } else {
            std::ostringstream oss;
            if (v.isUninit()) oss << "Uninitialized";
            else oss << v;
            res = Value(oss.str());
        }
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_assert_return_type(uint64_t a_bits) {
    JIT_CALLOUT_TRY
    VM::activeVM->execAssertReturnType(Value::fromRawBits(a_bits));
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_inherit(uint64_t sub_bits, uint64_t super_bits) {
    JIT_CALLOUT_TRY
    Value subClass = Value::fromRawBits(sub_bits);
    Value superClass = Value::fromRawBits(super_bits);
    if (!subClass.isClass() || !superClass.isClass()) JC2_THROW(RuntimeError, "Inheritance requires two classes.");
    auto sub = static_cast<ObjClass*>(subClass.asObj());
    auto sup = static_cast<ObjClass*>(superClass.asObj());
    if (sup->isTrait)
        JC2_THROW(TypeError, "'" + sup->name + "' is a trait; compose it with 'with', not 'extends'.");
    if (sub) sub->parent = sup;
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_match_init(uint64_t b_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(b_bits);
    Value res;
    if (val.isInstance()) {
        auto [method, owner] = vm->findDunder(val, "__match__");
        if (method) {
            Value view = vm->callDunder(val, method, owner, {});
            if (view.as_bits != val.as_bits) {
                res = view;
            } else {
                res = val;
            }
        } else {
            res = val;
        }
    } else {
        res = val;
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_global_ref(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    Value val = Value::fromRawBits(val_bits);
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
    if (vm->getConstGlobals().count(name)) JC2_THROW(RuntimeError, "Cannot modify const variable '" + name + "'.");
    if (!vm->hasGlobal(name) && vm->getNativeBuiltins().find(name) == vm->getNativeBuiltins().end() && vm->getBuiltinValue(name).isNone()) {
        JC2_THROW(RuntimeError, "Undefined variable '" + name + "'.");
    }
    vm->setGlobal(name, val);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_const_global(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    Value val = Value::fromRawBits(val_bits);
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
    if (vm->getConstGlobals().count(name)) JC2_THROW(RuntimeError, "Cannot redefine const variable '" + name + "'.");
    vm->setGlobal(name, val);
    vm->setConstGlobal(name);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_delete_global(uint32_t bx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    const std::string& name = chunk->constants[bx].asString();
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot delete context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot delete context keyword 'namespace'.");
    if (vm->getConstGlobals().count(name)) JC2_THROW(RuntimeError, "Cannot delete const variable '" + name + "'.");
    if (!vm->hasGlobal(name)) JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
    vm->removeGlobal(name);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_private(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    Value obj = Value::fromRawBits(obj_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value result;

    // ★ 私有属性读取不再在读取时绑定接收者：调用点会把当前 self 交给它。
    //   私有可见性由上面的 findPrivateMember 词法检查负责，与绑定无关。
    auto bindPrivate = [](ObjClosure* rawMethod, ObjClass*, Value) -> Value {
        return Value(rawMethod);
    };

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, inst, keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
            JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdv->isFunctionClosure()) {
            result = bindPrivate(pdv->asFunction(), foundIn ? foundIn : owner, Value(inst));
        } else {
            result = *pdv;
        }
    } else if (obj.isClass()) {
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
            JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdv->isFunctionClosure()) {
            result = bindPrivate(pdv->asFunction(), foundIn ? foundIn : owner, Value::none());
        } else {
            result = *pdv;
        }
    } else {
        JC2_THROW(RuntimeError, "Cannot get private property on this type.");
    }

    frame->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_private(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, inst, keyVal.asString(), pdv, pdf, lexical, &foundIn, true)) {
            JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdf.is_const) JC2_THROW(RuntimeError, "Cannot modify const private property '" + keyVal.asString() + "'.");
        bool classFieldDecl = false;
        if (foundIn && !inst->hasPrivate(foundIn, keyVal.asString())) {
            const PropertyDescriptor* ce = foundIn->ownPrivate(keyVal.asString());
            classFieldDecl = (ce && ce->is_field_decl);
        }
        if (classFieldDecl) {
            inst->putPrivate(foundIn, keyVal.asString(), val, false);
        } else {
            *pdv = val;
        }
    } else if (obj.isClass()) {
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
            JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdf.is_const) JC2_THROW(RuntimeError, "Cannot modify const private static property '" + keyVal.asString() + "'.");
        *pdv = val;
    } else {
        JC2_THROW(RuntimeError, "Cannot set private property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_private(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        if (inst->hasPrivate(owner, keyVal.asString())) JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' already defined.");

        inst->putPrivate(owner, keyVal.asString(), val, false);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        auto it = cls->properties.find(keyVal.asString());
        if (it != cls->properties.end() && !it->second.is_field_decl && it->second.is_local) JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' already defined.");
        cls->properties[keyVal.asString()] = {val, false, true, false, true, false};
    } else {
        JC2_THROW(RuntimeError, "Cannot set private property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_private_const(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        if (inst->hasPrivate(owner, keyVal.asString())) JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' already defined.");

        inst->putPrivate(owner, keyVal.asString(), val, true);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        auto it = cls->properties.find(keyVal.asString());
        if (it != cls->properties.end() && !it->second.is_field_decl && it->second.is_local) JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' already defined.");
        cls->properties[keyVal.asString()] = {val, true, true, false, true, false};
    } else {
        JC2_THROW(RuntimeError, "Cannot set private property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_prop(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        std::string keyStr = keyVal.asString();
        const PropFlags pdesc = inst->propFlags(keyStr);
        if (inst->ownHas(keyStr)) {if (pdesc.is_local) JC2_THROW(RuntimeError, "Cannot access private property '" + keyStr + "' externally.");
            JC2_THROW(RuntimeError, "Property '" + keyStr + "' already defined.");}

        inst->ownPut(keyStr, val, false, false);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        std::string keyStr = keyVal.asString();
        auto it = cls->properties.find(keyStr);
        if (it != cls->properties.end()) JC2_THROW(RuntimeError, "Static property '" + keyStr + "' already defined.");
        cls->properties[keyStr] = {val, false, false, false, true};
    } else {
        JC2_THROW(RuntimeError, "Cannot define property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_prop_const(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        std::string keyStr = keyVal.asString();
        const PropFlags pdesc = inst->propFlags(keyStr);
        if (inst->ownHas(keyStr)) {if (pdesc.is_local) JC2_THROW(RuntimeError, "Cannot access private property '" + keyStr + "' externally.");
            JC2_THROW(RuntimeError, "Property '" + keyStr + "' already defined.");}

        inst->ownPut(keyStr, val, true, false);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        std::string keyStr = keyVal.asString();
        auto it = cls->properties.find(keyStr);
        if (it != cls->properties.end()) JC2_THROW(RuntimeError, "Static property '" + keyStr + "' already defined.");
        cls->properties[keyStr] = {val, true, false, false, true};
    } else {
        JC2_THROW(RuntimeError, "Cannot define property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_method(uint64_t class_bits, uint64_t closure_bits, uint32_t nameIdx, const Chunk* chunk, int kind) {
    JIT_CALLOUT_TRY
    const std::string& methodName = chunk->constants[nameIdx].asString();
    Value classVal = Value::fromRawBits(class_bits);
    Value closureVal = Value::fromRawBits(closure_bits);
    if (!classVal.isClass()) JC2_THROW(RuntimeError, "METHOD requires a class.");
    auto cls = static_cast<ObjClass*>(classVal.asObj());
    if (closureVal.isFunctionClosure()) {
        ObjClosure* fn = closureVal.asFunction();
        bool isPrivate = (kind & 1) != 0;
        bool isConst = (kind & 2) != 0;
        bool isAbstract = (kind & 4) != 0;
        // ★ 与解释器的 METHOD 同一分流：生命周期钩子进专用槽位，不进成员表
        if (methodName == JC2_USER_INIT_NAME || methodName == "<finalize>" || methodName == JC2_FIELD_INIT_NAME) {
            fn->owner_class = cls;
            PropertyDescriptor pd{closureVal, false, false, isAbstract};
            if (methodName == JC2_USER_INIT_NAME) cls->initFn = pd;
            else if (methodName == "<finalize>") cls->finalizeFn = pd;
            else cls->fieldInitFn = pd;
            return;
        }
        if (isPrivate) {
            fn->is_local = true;
            fn->owner_class = cls;
            // ★ 与解释器的 METHOD_PRIVATE 同一落点：私有方法只进本类私有表（纯名字），
            //   原先 JIT 写 properties、解释器写 members，两条路径的表都不一样。
            if (cls) {
                cls->privateMembers[methodName] = {closureVal, isConst, true, isAbstract};
            }
        } else {
            if (cls) {
                fn->owner_class = cls;   // 与解释器一致：私有属性按词法解析要用定义类
                // ★ 与解释器的 OpCode::METHOD 保持同一套校验：覆盖 trait 默认方法
                //   必须签名一致。JIT 走的是独立实现，漏了这里就等于给 JIT 开后门。
                checkTraitDefaultOverride(cls, methodName, fn);
                cls->properties[methodName] = {closureVal, isConst, false, isAbstract};
                cls->ownMembers.insert(methodName);
            }
        }
    } else {
        JC2_THROW(RuntimeError, "Invalid closure type for method.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_with_trait(uint64_t cls_bits, uint64_t trait_bits) {
    JIT_CALLOUT_TRY
    Value classVal = Value::fromRawBits(cls_bits);
    Value traitVal = Value::fromRawBits(trait_bits);
    if (!classVal.isClass() || !traitVal.isClass()) JC2_THROW(RuntimeError, "WITH_TRAIT requires two classes.");
    auto cls = static_cast<ObjClass*>(classVal.asObj());
    auto tr = static_cast<ObjClass*>(traitVal.asObj());
    if (!tr->isTrait) JC2_THROW(TypeError, "'" + tr->name + "' is not a trait.");
    applyTrait(cls, tr, cls->ownMembers);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_freeze_class(uint64_t cls_bits) {
    JIT_CALLOUT_TRY
    Value classVal = Value::fromRawBits(cls_bits);
    if (!classVal.isClass()) JC2_THROW(RuntimeError, "FREEZE_CLASS requires a class.");
    auto cls = static_cast<ObjClass*>(classVal.asObj());
    cls->is_frozen = true;
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_matrix_comp_append(uint64_t acc_bits, uint64_t elem_bits) {
    JIT_CALLOUT_TRY
    Value elem = Value::fromRawBits(elem_bits);
    Value m;
    if (elem.isObjType(ObjType::REAL_MATRIX) || elem.isObjType(ObjType::COMPLEX_MATRIX) || elem.isObjType(ObjType::SYM_MATRIX)) {
        m = elem;
    } else if (elem.isSymbolic()) {
        m = Value(SymMatrix(1, 1, { elem.asSymbolic() }));
    } else if (elem.isComplex()) {
        m = Value(ComplexMatrix(1, 1, { elem.asComplex() }));
    } else if (elem.isNumber() || elem.isBigInt() || elem.isObjType(ObjType::FRACTION)) {
        try {
            m = Value(RealMatrix(1, 1, { elem.asFloat() }));
        } catch (...) {
            JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
        }
    } else {
        JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
    }
    GcValueGuard mGuard(m);
    static_cast<ObjList*>(Value::fromRawBits(acc_bits).asObj())->vec.push_back(m);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_matrix_comp_end(uint64_t acc_bits) {
    JIT_CALLOUT_TRY
    Value accVal = Value::fromRawBits(acc_bits);
    auto l = static_cast<ObjList*>(accVal.asObj());
    auto& vec = l->vec;
    Value rowResult;
    if (vec.empty()) {
        rowResult = Value(RealMatrix(1, 0));
    } else {
        bool hasComplex = false, hasSymbolic = false;
        for (const auto& v : vec) {
            if (v.isObjType(ObjType::COMPLEX_MATRIX)) hasComplex = true;
            if (v.isObjType(ObjType::SYM_MATRIX)) hasSymbolic = true;
        }
        try {
            for (int j = 0; j < static_cast<int>(vec.size()); ++j) {
                Value cell = vec[j];
                if (hasSymbolic) {
                    if (cell.isObjType(ObjType::REAL_MATRIX) || cell.isObjType(ObjType::COMPLEX_MATRIX)) {
                        cell = Value(cell.asSymMatrix());
                    }
                } else if (hasComplex && cell.isObjType(ObjType::REAL_MATRIX)) {
                    cell = Value(cell.asComplexMatrix());
                }
                if (rowResult.isNone()) {
                    rowResult = cell;
                } else {
                    if (hasSymbolic)
                        rowResult = Value(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjSymMatrix*>(cell.asObj())->mat));
                    else if (hasComplex)
                        rowResult = Value(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjComplexMatrix*>(cell.asObj())->mat));
                    else
                        rowResult = Value(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjRealMatrix*>(cell.asObj())->mat));
                }
            }
        } catch (const jc::Jc2Error& e) {
            JC2_THROW(RuntimeError, "Matrix comprehension concatenation failed: " + e.message);
        } catch (...) {
            JC2_THROW(RuntimeError, "Matrix comprehension concatenation failed.");
        }
    }
    VM::activeVM->getCurrentFrame()->jitReturnSlot = rowResult;
    return rowResult.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_match_shape(uint64_t b_bits, uint32_t shapeIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    const auto& sp = chunk->shapePatterns[shapeIdx];
    uint32_t minRows = sp.minRows, maxRows = sp.maxRows, minCols = sp.minCols, maxCols = sp.maxCols;
    uint8_t exactMask = sp.exactMask;
    Value val = Value::fromRawBits(b_bits);
    bool matched = false;
    bool is1DPattern = (exactMask & 2) != 0;

    if (val.isObjType(ObjType::LIST)) {
        if (is1DPattern) {
            uint32_t len = static_cast<uint32_t>(static_cast<ObjList*>(val.asObj())->vec.size());
            matched = (len >= minCols && (maxCols == 0xFFFFFFFF || len <= maxCols));
        }
    } else if (val.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
        if (is1DPattern) {
            matched = false;
        } else {
            bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
            bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
            if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
            else matched = rMatch && cMatch;
        }
    } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
        if (is1DPattern) {
            matched = false;
        } else {
            bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
            bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
            if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
            else matched = rMatch && cMatch;
        }
    } else if (val.isObjType(ObjType::SYM_MATRIX)) {
        const auto& m = static_cast<ObjSymMatrix*>(val.asObj())->mat;
        if (is1DPattern) {
            matched = false;
        } else {
            bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
            bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
            if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
            else matched = rMatch && cMatch;
        }
    }

    Value res = Value(matched);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}


}  // namespace jc
