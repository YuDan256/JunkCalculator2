#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmIndexSet.h"
#include "vm/internal/JitCalloutMacros.h"
#include "vm/internal/JitRuntime.h"
#include "lib/ExtensionBridge.h"
#include "memory/GcHeap.h"
#include <iostream>

namespace jc {

uint64_t jc2_jit_call_helper(uint64_t callee_bits, Value* current_regs, uint64_t* arg_bits, uint32_t argc) {
    JIT_CALLOUT_TRY
    (void)current_regs;
    Value callee = Value::fromRawBits(callee_bits);
    std::vector<Value> args(argc);
    for (uint32_t i = 0; i < argc; ++i) args[i] = Value::fromRawBits(arg_bits[i]);
    
    while (true) {
        if (callee.isString()) {
            const std::string& tag = callee.asString();
            Value gVal = VM::activeVM->getGlobal(tag);
            if (!gVal.isNone()) {
                callee = gVal;
                continue;
            } else {
                auto nIt = VM::activeVM->getNativeBuiltins().find(tag);
                if (nIt != VM::activeVM->getNativeBuiltins().end()) {
                    callee = VM::activeVM->getBuiltinClosure(tag);
                    continue;
                } else {
                    JC2_THROW(RuntimeError, "Unknown function or not callable '" + tag + "'.");
                }
            }
        }

        if (callee.isType()) {
            ObjTypeDef* td = static_cast<ObjTypeDef*>(callee.asObj());
            if (td->converter) {
                Value res = VM::activeVM->callTypeConverter(td, static_cast<int>(argc), 0, args.data());
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            }
            if (td->types.size() == 1 && std::holds_alternative<BuiltinType>(td->types[0])) {
                BuiltinType bt = std::get<BuiltinType>(td->types[0]);
                if (bt == BuiltinType::TYPE_DEF) {
                    if (argc != 1) JC2_THROW(TypeError, "type() expects 1 argument.");
                    Value v = args[0];
                    std::vector<std::variant<BuiltinType, ObjClass*>> newTypes;
                    if (v.isType()) {
                        newTypes.push_back(BuiltinType::TYPE_DEF);
                    } else if (v.isClass()) {
                        newTypes.push_back(BuiltinType::CLASS);
                    } else if (v.isInstance()) {
                        newTypes.push_back(v.asInstance()->classDef);
                    } else {
                        BuiltinType vbt = BuiltinType::ANY;
                        if (v.isInt32() || v.isBigInt()) vbt = BuiltinType::INT;
                        else if (v.isFloat()) vbt = BuiltinType::FLOAT;
                        else if (v.isString()) vbt = BuiltinType::STRING;
                        else if (v.isBool()) vbt = BuiltinType::BOOL;
                        else if (v.isNone()) vbt = BuiltinType::NONE_TYPE;
                        else if (v.isObjType(ObjType::LIST)) vbt = BuiltinType::LIST;
                        else if (v.isObjType(ObjType::DICT)) vbt = BuiltinType::DICT;
                        else if (v.isObjType(ObjType::SET)) vbt = BuiltinType::SET;
                        else if (v.isObjType(ObjType::FRACTION)) vbt = BuiltinType::FRACTION;
                        else if (v.isObjType(ObjType::COMPLEX)) vbt = BuiltinType::COMPLEX;
                        else if (v.isObjType(ObjType::SYMBOLIC)) vbt = BuiltinType::SYMBOLIC;
                        else if (v.isObjType(ObjType::REAL_MATRIX)) vbt = BuiltinType::REALMAT;
                        else if (v.isObjType(ObjType::COMPLEX_MATRIX)) vbt = BuiltinType::COMPLEXMAT;
                        else if (v.isObjType(ObjType::SYM_MATRIX)) vbt = BuiltinType::SYMMAT;
                        else if (v.isFunctionClosure()) vbt = BuiltinType::FUNC;
                        else if (v.isObjType(ObjType::NAMESPACE)) vbt = BuiltinType::NAMESPACE;
                        else if (v.isObjType(ObjType::SLICE)) vbt = BuiltinType::SLICE;
                        else if (v.isTask()) vbt = BuiltinType::TASK;
                        newTypes.push_back(vbt);
                    }
                    Value res(internType(std::move(newTypes)));
                    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                    return res.as_bits;
                }
            }
            JC2_THROW(TypeError, "This type object is not callable.");
        }

        if (callee.isFunctionClosure()) {
            ObjClosure* cl = callee.asFunction();
            if (cl->isBytecode()) {
                int fnIdx = cl->compiledFnIndex;
                Value res = VM::activeVM->callVMFunction(fnIdx, args, cl, Value::none(), Value::none());
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            } else if (cl->isNative()) {
                // ★ 与解释器 execCall 的 native 分支保持一致：只要声明了 rest/仅关键字/kwargs，
                //   一律走 alignArguments，把 rest 收集成 list（否则 print 等变参函数收到未打包的字符串）。
                const std::vector<Value>* argPtr = &args;
                std::vector<Value> aligned;
                bool hasRest = !cl->restName.empty() || !cl->kwargNames.empty() || !cl->kwargsName.empty();
                if (hasRest) {
                    aligned = VM::activeVM->alignArguments(static_cast<int>(argc), 0, args.data(),
                        cl->paramNames, cl->restName, cl->kwargNames, cl->kwargsName,
                        Value::none(), cl->kwargHasDefault);
                    argPtr = &aligned;
                }
                auto factoryIt = VM::activeVM->nativeOperationFactories.find(cl);
                if (factoryIt != VM::activeVM->nativeOperationFactories.end()) {
                    if (factoryIt->second(Value::none(), *argPtr)) {
                        jit::g_jit_operation_deopt = 1;
                        return 0;
                    }
                }
                helpers::nativeSelfStack.push_back(Value::none());
                helpers::nativeClassStack.push_back(cl->owner_class ? Value(cl->owner_class) : Value::none());
                Value res;
                try {
                    auto& fn = std::any_cast<NativeCallable&>(cl->nativeFn);
                    res = fn(*argPtr);
                } catch (...) {
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                    throw;
                }
                helpers::nativeSelfStack.pop_back();
                helpers::nativeClassStack.pop_back();
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            }
        } else if (callee.isClass()) {
            auto cls = static_cast<ObjClass*>(callee.asObj());
            if (cls->isTrait) JC2_THROW(TypeError, "'" + cls->name + "' is a trait and cannot be instantiated.");
            if (cls->native_allocator) {
                Value res = cls->native_allocator(args);
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            }
            auto instance = GcHeap::get().allocate<ObjInstance>();
            Value res(instance);
            GcValueGuard guard(res);
            instance->classDef = cls;
            VM::activeVM->snapshotMembers(cls, res);   // ★ 构造快照：类模板 → 实例成员（docs/OOP_MODEL_DESIGN.md §2.4）
            
            // ★ 与解释器的类调用分支保持一致（VM.cpp 解释器路径）：
            //   ① 先跑字段默认值初始化器 ② 用 findInitMethod 查找初始化器
            //   （初始化器不在 cls->properties 里，自建查找会漏掉，导致实例缺少字段）。
            VM::activeVM->runFieldInitializers(cls, res);
            ObjClosure* initMethod = VM::activeVM->findInitMethod(cls);
            if (!initMethod) VM::activeVM->checkRequiredMembersInitialized(cls, res);
            
            if (initMethod) {
                if (initMethod->isBytecode()) {
                    VM::activeVM->callVMFunction(initMethod->compiledFnIndex, args, initMethod, res, Value(cls));
                } else if (initMethod->isNative()) {
                    helpers::nativeSelfStack.push_back(res);
                    helpers::nativeClassStack.push_back(Value(cls));
                    auto& fn = std::any_cast<NativeCallable&>(initMethod->nativeFn);
                    fn(args);
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                }
            }
            VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
            return res.as_bits;
        } else if (callee.isInstance()) {
            auto inst = callee.asInstance();
            ObjClosure* method = nullptr;
            ObjClass* owningClass = nullptr;
            auto c = inst->classDef;
            while (c) {
                const PropertyDescriptor* pit = c->findMember("__call__");
                if (pit && !pit->is_static && pit->val.isFunctionClosure()) {
                    method = pit->val.asFunction();
                    owningClass = c;
                    break;
                }
                c = c->parent;
            }
            if (method) {
                if (method->isBytecode()) {
                    Value res = VM::activeVM->callVMFunction(method->compiledFnIndex, args, method, callee, Value(owningClass));
                    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                    return res.as_bits;
                } else if (method->isNative()) {
                    helpers::nativeSelfStack.push_back(callee);
                    helpers::nativeClassStack.push_back(Value(owningClass));
                    Value res;
                    try {
                        auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
                        res = fn(args);
                    } catch (...) {
                        helpers::nativeSelfStack.pop_back();
                        helpers::nativeClassStack.pop_back();
                        throw;
                    }
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                    return res.as_bits;
                }
            }
        }
        JC2_THROW(InternalError, "Target is not callable.");
    }
    JIT_CALLOUT_CATCH
}


uint64_t jc2_jit_build_list(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjList* list = GcHeap::get().allocate<ObjList>();
    Value res(list);
    GcValueGuard guard(res);
    list->vec.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        list->vec.push_back(Value::fromRawBits(values[i]));
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_dict(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjDict* dict = GcHeap::get().allocate<ObjDict>();
    Value res(dict);
    GcValueGuard guard(res);
    dict->values.reserve(count);
    dict->keyMap.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        dict->set(Value::fromRawBits(values[i * 2]), Value::fromRawBits(values[i * 2 + 1]));
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_set(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjSet* set = GcHeap::get().allocate<ObjSet>();
    Value res(set);
    GcValueGuard guard(res);
    set->keys.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        set->add(Value::fromRawBits(values[i]));
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_matrix(uint64_t* values, int total, uint32_t shapeIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    const auto& shape = chunk->matrixShapes[shapeIdx];
    uint16_t rows = shape.rows;
    const std::vector<uint16_t>& rowCols = shape.rowCols;

    std::vector<Value> vals(total);
    for (int _i = 0; _i < static_cast<int>(total); ++_i) vals[_i] = Value::fromRawBits(values[_i]);

    bool hasComplex = false;
    bool hasSymbolic = false;
    bool hasOther = false;

    auto canBeMatrixElement = [](const Value& v) -> bool {
        return v.isNumber() || v.isObjType(ObjType::BIGINT) || v.isObjType(ObjType::FRACTION) ||
            v.isObjType(ObjType::COMPLEX) ||
            v.isObjType(ObjType::SYMBOLIC) ||
            v.isObjType(ObjType::REAL_MATRIX) || v.isObjType(ObjType::COMPLEX_MATRIX) || 
            v.isObjType(ObjType::SYM_MATRIX);
    };

    for (int ii = 0; ii < total; ++ii) {
        const Value& v = vals[ii];
        if (v.isObjType(ObjType::COMPLEX) || v.isObjType(ObjType::COMPLEX_MATRIX)) hasComplex = true;
        if (v.isSymbolic() || v.isObjType(ObjType::SYM_MATRIX)) hasSymbolic = true;
        if (!canBeMatrixElement(v)) {
            hasOther = true;
        } else if (v.isObjType(ObjType::BIGINT) || v.isObjType(ObjType::FRACTION)) {
            try { v.asFloat(); } catch (...) { 
                if (!hasSymbolic) hasOther = true; 
            }
        }
    }

    Value result;

    if (hasOther) {
        JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
    } else {
        // 统一拼接：标量当 1×1 矩阵，先每行 integR，再各行 integC
        auto extractCell = [&](Value& cell) {
            if (!cell.isObjType(ObjType::REAL_MATRIX) && !cell.isObjType(ObjType::COMPLEX_MATRIX) && !cell.isObjType(ObjType::SYM_MATRIX)) {
                if (hasSymbolic) {
                    cell = Value(SymMatrix(1, 1, { cell.asSymbolic() }));
                } else if (hasComplex) {
                    cell = Value(ComplexMatrix(1, 1, { cell.asComplex() }));
                } else {
                    cell = Value(RealMatrix(1, 1, { cell.asFloat() }));
                }
            }
            if (hasSymbolic) {
                if (cell.isObjType(ObjType::REAL_MATRIX) || cell.isObjType(ObjType::COMPLEX_MATRIX)) {
                    cell = Value(cell.asSymMatrix());
                }
            } else if (hasComplex && cell.isObjType(ObjType::REAL_MATRIX)) {
                cell = Value(cell.asComplexMatrix());
            }
        };

        try {
            int idx = 0;
            Value matResult = Value::none();
            for (int i = 0; i < rows; ++i) {
                Value rowResult = Value::none();
                int cols = rowCols[i];
                for (int j = 0; j < cols; ++j) {
                    Value cell = vals[idx++];
                    extractCell(cell);
                    if (rowResult.isNone()) {
                        rowResult = cell;
                    } else {
                        if (hasSymbolic) rowResult = Value(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjSymMatrix*>(cell.asObj())->mat));
                        else if (hasComplex) rowResult = Value(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjComplexMatrix*>(cell.asObj())->mat));
                        else rowResult = Value(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjRealMatrix*>(cell.asObj())->mat));
                    }
                }
                if (matResult.isNone()) {
                    matResult = rowResult;
                } else {
                    if (hasSymbolic) matResult = Value(static_cast<ObjSymMatrix*>(matResult.asObj())->mat.integC(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat));
                    else if (hasComplex) matResult = Value(static_cast<ObjComplexMatrix*>(matResult.asObj())->mat.integC(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat));
                    else matResult = Value(static_cast<ObjRealMatrix*>(matResult.asObj())->mat.integC(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat));
                }
            }
            result = matResult;
        } catch (const jc::Jc2Error& e) {
            JC2_THROW(RuntimeError, "Block matrix concatenation failed: " + e.message);
        } catch (...) {
            JC2_THROW(RuntimeError, "Block matrix concatenation failed.");
        }
    }
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_slice(uint64_t start_bits, uint64_t stop_bits, uint64_t step_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjSlice* slice = GcHeap::get().allocate<ObjSlice>();
    Value res(slice);
    GcValueGuard guard(res);
    
    auto readInt = [&](const Value& v) -> int {
        if (v.isNone()) return ObjSlice::SLICE_NONE;
        int64_t val64 = 0;
        if (v.isInt32()) {
            val64 = v.asInt32();
        } else if (v.isFloat()) {
            val64 = static_cast<int64_t>(std::round(v.asFloatRaw()));
        } else if (v.isBigInt()) {
            try {
                val64 = v.asBigInt().toInt64();
            } catch (...) {
                JC2_THROW(ValueError, "slice absolute value exceeds 2^31-1.");
            }
        } else {
            val64 = static_cast<int64_t>(std::round(v.asFloat()));
        }
        if (val64 > 2147483647LL || val64 < -2147483647LL) {
            JC2_THROW(ValueError, "slice absolute value exceeds 2^31-1.");
        }
        return static_cast<int>(val64);
    };
    
    slice->start = readInt(Value::fromRawBits(start_bits));
    slice->end = readInt(Value::fromRawBits(stop_bits));
    slice->step = readInt(Value::fromRawBits(step_bits));
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_class(uint32_t nameIdx, const Chunk* chunk, int isTrait) {
    JIT_CALLOUT_TRY
    const std::string& name = chunk->constants[nameIdx].asString();
    auto cls = GcHeap::get().allocate<ObjClass>();
    cls->name = name;
    cls->isTrait = (isTrait != 0);
    Value res(cls);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_dict_init() {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjDict* dict = GcHeap::get().allocate<ObjDict>();
    Value res(dict);
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_dict_append(uint64_t dict_bits, uint64_t key_bits, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    
    Value dictVal = Value::fromRawBits(dict_bits);
    Value keyVal = Value::fromRawBits(key_bits);
    Value valVal = Value::fromRawBits(val_bits);
    
    if (dictVal.isObjType(ObjType::DICT)) {
        static_cast<ObjDict*>(dictVal.asObj())->set(keyVal, valVal);
    } else {
        JC2_THROW(RuntimeError, "DICT_APPEND target is not a dict.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_ref_param(uint32_t bx) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (frame->refParamsBase == -1) JC2_THROW(RuntimeError, "Invalid ref param index.");
    Value res = vm->readUpvalue(static_cast<ObjUpVal*>(vm->getRegisters()[frame->refParamsBase + bx].asObj()));
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_ref_param(uint32_t bx, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (frame->refParamsBase == -1) JC2_THROW(RuntimeError, "Invalid ref param index.");
    Value val = Value::fromRawBits(val_bits);
    vm->writeUpvalue(static_cast<ObjUpVal*>(vm->getRegisters()[frame->refParamsBase + bx].asObj()), val);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_set_global(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    Value val = Value::fromRawBits(val_bits);
    
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
    
    vm->setGlobal(name, val);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_global(uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    
    if (name == "<class>") {
        ic.cachedGlobalSlot = -2;
        Value ctx = vm->getCurrentFrame()->classContext;
        if (ctx.isNone()) JC2_THROW(RuntimeError, "'class' accessed outside of context.");
        vm->getCurrentFrame()->jitReturnSlot = ctx;
        return ctx.as_bits;
    }
    
    Value val = vm->getGlobal(name);
    if (!val.isNone()) {
        vm->getCurrentFrame()->jitReturnSlot = val;
        return val.as_bits;
    }
    
    Value builtinVal = vm->getBuiltinValue(name);
    if (builtinVal.isNone()) builtinVal = vm->getBuiltinClosure(name);
    if (!builtinVal.isNone()) {
        vm->setGlobal(name, builtinVal);
        vm->getCurrentFrame()->jitReturnSlot = builtinVal;
        return builtinVal.as_bits;
    }
    
    JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_namespace(uint64_t* values, uint32_t count, uint32_t nameIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    int base = frame->registerBase;
    const std::string& nsName = chunk->constants[nameIdx].asString();
    ObjNamespace* ns = GcHeap::get().allocate<ObjNamespace>();
    Value res(ns);
    GcValueGuard guard(res);
    ns->name = nsName;
    
    for (uint32_t i = 0; i < count; ++i) {
        Value keyVal = Value::fromRawBits(values[i * 3]);
        Value slotVal = Value::fromRawBits(values[i * 3 + 1]);
        Value isConstVal = Value::fromRawBits(values[i * 3 + 2]);
        
        std::string key = keyVal.asString();
        int slot = static_cast<int>(slotVal.asFloat());
        bool isConst = isConstVal.truthy();
        
        ObjUpVal* upval = vm->captureUpvaluePublic(base + slot);
        ns->fields[key] = { upval, isConst };
    }
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_concat_strings(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    bool allStrings = true;
    size_t totalLen = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Value v = Value::fromRawBits(values[i]);
        if (v.isString()) {
            totalLen += v.asString().size();
        } else {
            allStrings = false;
            break;
        }
    }
    
    std::string result;
    if (allStrings) {
        result.reserve(totalLen);
        for (uint32_t i = 0; i < count; ++i) {
            result += Value::fromRawBits(values[i]).asString();
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            Value v = Value::fromRawBits(values[i]);
            if (v.isString()) {
                result += v.asString();
            } else {
                std::ostringstream oss;
                if (v.isUninit()) oss << "Uninitialized";
                else oss << v;
                result += oss.str();
            }
        }
    }
    Value res(result);
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_format_string(uint64_t val_bits, uint32_t specIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(val_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(val_bits);
    const std::string& spec = chunk->constants[specIdx].asString();

    char align = '\0';
    int width = 0;
    int precision = -1;
    char type = '\0';
    size_t si = 0;
    if (si < spec.size() && (spec[si] == '<' || spec[si] == '>' || spec[si] == '^'))
        align = spec[si++];
    while (si < spec.size() && spec[si] >= '0' && spec[si] <= '9')
        width = width * 10 + (spec[si++] - '0');
    if (si < spec.size() && spec[si] == '.') {
        si++; precision = 0;
        while (si < spec.size() && spec[si] >= '0' && spec[si] <= '9')
            precision = precision * 10 + (spec[si++] - '0');
    }
    if (si < spec.size()) type = spec[si++];

    std::ostringstream oss;
    if (type == 'f' || type == 'e') {
        if (precision >= 0) oss << std::fixed << std::setprecision(precision);
        if (type == 'e') oss << std::scientific;
        oss << val.asFloat();
    }
    else if (type == 'd') { oss << static_cast<int64_t>(std::round(val.asFloat())); }
    else if (type == 'x') { oss << std::hex << static_cast<int64_t>(std::round(val.asFloat())); }
    else { oss << val; }

    std::string result = oss.str();
    if (width > 0 && static_cast<int>(result.size()) < width) {
        int pad = width - static_cast<int>(result.size());
        if (align == '<') result += std::string(pad, ' ');
        else if (align == '^') {
            int l = pad / 2, r = pad - l;
            result = std::string(l, ' ') + result + std::string(r, ' ');
        }
        else result = std::string(pad, ' ') + result;
    }
    Value res(result);
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_prop(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(obj_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    
    Value obj = Value::fromRawBits(obj_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        const PropFlags pdesc = inst->propFlags(keyVal.asString());
        if (inst->ownHas(keyVal.asString()) && !inst->propFlags(keyVal.asString()).is_local) {vm->getCurrentFrame()->jitReturnSlot = *inst->ownGet(keyVal.asString());
            return inst->ownGet(keyVal.asString())->as_bits;}

    } else if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
            if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                vm->getCurrentFrame()->jitReturnSlot = d->values[ic.cachedFieldIndex];
                return d->values[ic.cachedFieldIndex].as_bits;
            }
        }
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(it->second);
            vm->getCurrentFrame()->jitReturnSlot = d->values[it->second];
            return d->values[it->second].as_bits;
        }
    }

    const std::string& field = keyVal.asString();
    bool found = false;
    Value result;
    
    BuiltinType objBt = BuiltinType::UNKNOWN;
    if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
    else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
    else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
    else if (obj.isString()) objBt = BuiltinType::STRING;
    else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
    else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
    else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

    if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
        auto rawMethod = ic.cachedMethod;
        result = Value(rawMethod);
        found = true;
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            auto rawMethod = ic.cachedMethod;
            result = Value(rawMethod);
            found = true;
        }
        if (!found) {
            auto cls = inst->classDef;
            while (cls) {
                const PropertyDescriptor* it = cls->ownMember(field);
                if (it && !it->is_local && !it->is_static && it->val.isFunctionClosure()) {
                    auto rawMethod = it->val.asFunction();
                    ic.cachedClassId = inst->classDef->classId;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = cls;
                    result = Value(rawMethod);
                    found = true;
                    break;
                }
                cls = cls->parent;
            }
            if (!found) {
                auto [getattrMethod, owner] = vm->findDunder(obj, "__getattr__");
                if (getattrMethod) {
                    try {
                        result = vm->callDunder(obj, getattrMethod, owner, {Value(field)});
                        found = true;
                    } catch (...) {
                        found = false;
                    }
                }
            }
        }
    } else if (!found) {
        ObjClass* nativeProto = nullptr;
        if (objBt == BuiltinType::LIST) nativeProto = vm->listProto;
        else if (objBt == BuiltinType::DICT) nativeProto = vm->dictProto;
        else if (objBt == BuiltinType::SET) nativeProto = vm->setProto;
        else if (objBt == BuiltinType::STRING) nativeProto = vm->stringProto;
        else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = vm->matrixProto;

        if (nativeProto) {
            auto it = nativeProto->properties.find(field);
            if (it != nativeProto->properties.end() && !it->second.is_local) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    ic.cachedBuiltinType = objBt;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = nativeProto;
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
            }
        }
    }
    
    if (!found && obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        auto it = ns->fields.find(field);
        if (it != ns->fields.end()) {
            result = *(it->second.upval->location);
            found = true;
        }
    } else if (!found && obj.isSlice()) {
        Value prop = obj.asSlice()->getProperty(field);
        if (!prop.isUninit()) {
            result = prop;
            found = true;
        }
    } else if (!found && obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            auto it = cls->properties.find(field);
            if (it != cls->properties.end() && !it->second.is_local && it->second.is_static) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
                break;
            }
            cls = cls->parent;
        }
    }
    
    if (!found) {
        if (ic.cachedGlobalSlot == -4) {
            

            result = vm->getBuiltinClosure(field);
            found = true;
        } else {
            if (ic.cachedGlobalSlot >= 0) {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            } else {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            }

            if (!found) {
                const auto& nativeBuiltins = vm->getNativeBuiltins();
                auto nIt = nativeBuiltins.find(field);
                if (nIt != nativeBuiltins.end()) {
                    

                    

                    
                    ic.cachedGlobalSlot = -4;
                    ic.cachedNativeFn = std::make_any<NativeCallable>(nIt->second);
                    
                    result = vm->getBuiltinClosure(field);
                    found = true;
                }
            }
        }
    }

    if (!found) {
        JC2_THROW(RuntimeError, "Property '" + field + "' not found.");
    }
    
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_try_get_prop(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(obj_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    
    Value obj = Value::fromRawBits(obj_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        const PropFlags pdesc = inst->propFlags(keyVal.asString());
        if (inst->ownHas(keyVal.asString()) && !inst->propFlags(keyVal.asString()).is_local) {vm->getCurrentFrame()->jitReturnSlot = *inst->ownGet(keyVal.asString());
            return inst->ownGet(keyVal.asString())->as_bits;}

    } else if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
            if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                vm->getCurrentFrame()->jitReturnSlot = d->values[ic.cachedFieldIndex];
                return d->values[ic.cachedFieldIndex].as_bits;
            }
        }
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(it->second);
            vm->getCurrentFrame()->jitReturnSlot = d->values[it->second];
            return d->values[it->second].as_bits;
        }
    }

    const std::string& field = keyVal.asString();
    bool found = false;
    Value result;
    
    BuiltinType objBt = BuiltinType::UNKNOWN;
    if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
    else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
    else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
    else if (obj.isString()) objBt = BuiltinType::STRING;
    else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
    else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
    else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

    if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
        auto rawMethod = ic.cachedMethod;
        result = Value(rawMethod);
        found = true;
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            auto rawMethod = ic.cachedMethod;
            result = Value(rawMethod);
            found = true;
        }
        if (!found) {
            auto cls = inst->classDef;
            while (cls) {
                const PropertyDescriptor* it = cls->ownMember(field);
                if (it && !it->is_local && !it->is_static && it->val.isFunctionClosure()) {
                    auto rawMethod = it->val.asFunction();
                    ic.cachedClassId = inst->classDef->classId;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = cls;
                    result = Value(rawMethod);
                    found = true;
                    break;
                }
                cls = cls->parent;
            }
            if (!found) {
                auto [getattrMethod, owner] = vm->findDunder(obj, "__getattr__");
                if (getattrMethod) {
                    try {
                        result = vm->callDunder(obj, getattrMethod, owner, {Value(field)});
                        found = true;
                    } catch (...) {
                        found = false;
                    }
                }
            }
        }
    } else if (!found) {
        ObjClass* nativeProto = nullptr;
        if (objBt == BuiltinType::LIST) nativeProto = vm->listProto;
        else if (objBt == BuiltinType::DICT) nativeProto = vm->dictProto;
        else if (objBt == BuiltinType::SET) nativeProto = vm->setProto;
        else if (objBt == BuiltinType::STRING) nativeProto = vm->stringProto;
        else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = vm->matrixProto;

        if (nativeProto) {
            auto it = nativeProto->properties.find(field);
            if (it != nativeProto->properties.end() && !it->second.is_local) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    ic.cachedBuiltinType = objBt;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = nativeProto;
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
            }
        }
    }
    
    if (!found && obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        auto it = ns->fields.find(field);
        if (it != ns->fields.end()) {
            result = *(it->second.upval->location);
            found = true;
        }
    } else if (!found && obj.isSlice()) {
        Value prop = obj.asSlice()->getProperty(field);
        if (!prop.isUninit()) {
            result = prop;
            found = true;
        }
    } else if (!found && obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            auto it = cls->properties.find(field);
            if (it != cls->properties.end() && !it->second.is_local && it->second.is_static) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
                break;
            }
            cls = cls->parent;
        }
    }
    
    if (!found) {
        if (ic.cachedGlobalSlot == -4) {
            

            result = vm->getBuiltinClosure(field);
            found = true;
        } else {
            if (ic.cachedGlobalSlot >= 0) {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            } else {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            }

            if (!found) {
                const auto& nativeBuiltins = vm->getNativeBuiltins();
                auto nIt = nativeBuiltins.find(field);
                if (nIt != nativeBuiltins.end()) {
                    

                    

                    
                    ic.cachedGlobalSlot = -4;
                    ic.cachedNativeFn = std::make_any<NativeCallable>(nIt->second);
                    
                    result = vm->getBuiltinClosure(field);
                    found = true;
                }
            }
        }
    }

    if (!found) {
        result = Value::uninit();
    }
    
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

// ============================================================================
// opIn / opMatchType 辅助方法 + IN / IMPORT / MATCH_TYPE 的 callout
// ============================================================================
// ============================================================================
// opIterInit / opIterNext 辅助方法 + ITER_INIT / ITER_NEXT / ASSERT_PARAM_TYPE 的 callout
// ============================================================================

uint64_t jc2_jit_is_uninit(uint64_t val_bits) {
    Value val = Value::fromRawBits(val_bits);
    return val.isUninit() ? 1 : 0;
}

uint64_t jc2_jit_iter_init(uint64_t iterable_bits, uint32_t c) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(iterable_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value result = vm->opIterInit(Value::fromRawBits(iterable_bits), (uint8_t)c);
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_iter_next(uint64_t state_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(state_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value result = vm->opIterNext(Value::fromRawBits(state_bits));
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_assert_param_type(uint64_t a_bits, uint32_t b, uint32_t c) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    vm->execAssertParamType(Value::fromRawBits(a_bits), (int)b, c);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_assert_type(uint64_t a_bits, uint64_t b_bits, uint32_t c) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    vm->execAssertType(Value::fromRawBits(a_bits), Value::fromRawBits(b_bits), c);
    JIT_CALLOUT_CATCH_VOID
}


uint64_t jc2_jit_lookup_needs(uint64_t container_bits, uint64_t key_bits) {
    VM* vm = VM::activeVM;
    if (!vm) return 0;
    Value container = Value::fromRawBits(container_bits);
    if (!container.isObjType(ObjType::DICT) && !container.isObjType(ObjType::SET)) return 0;
    return vm->needsResumableLookup(container, Value::fromRawBits(key_bits)) ? 1 : 0;
}

uint64_t jc2_jit_in(uint64_t b_bits, uint64_t c_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(b_bits) || jc2_jit_value_is_instance(c_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    bool found = vm->opIn(Value::fromRawBits(b_bits), Value::fromRawBits(c_bits));
    return Value(found).as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_import(uint64_t b_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value path = Value::fromRawBits(b_bits);
    if (!path.isString()) JC2_THROW(RuntimeError, "import requires a string path.");
    Value result = vm->importModule(path.asString());
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_match_type(uint64_t b_bits, uint64_t c_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value result = vm->opMatchType(Value::fromRawBits(b_bits), Value::fromRawBits(c_bits));
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_is_subset(uint64_t b_bits, uint64_t c_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(b_bits) || jc2_jit_value_is_instance(c_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value result = vm->opIsSubset(Value::fromRawBits(b_bits), Value::fromRawBits(c_bits));
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_index_get(uint64_t* values, uint32_t dims, uint32_t noThrow) {

    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(values[0])) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();

    Value obj = Value::fromRawBits(values[0]);
    std::vector<Value> args;
    args.reserve(dims);
    for (uint32_t i = 0; i < dims; ++i) {
        args.push_back(Value::fromRawBits(values[1 + i]));
    }

    Value result;

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        auto [getitemMethod, owner] = vm->findDunder(obj, "__getitem__");
        if (getitemMethod) {
            try {
                result = vm->callDunder(obj, getitemMethod, owner, args);
            } catch (...) {
                if (noThrow) result = Value::uninit();
                else throw;
            }
        } else if (dims == 1 && args[0].isString()) {
            std::string keyStr = args[0].asString();
            if (isReservedInternalName(keyStr)) {
                if (noThrow) result = Value::uninit();
                else errAccessPrivateDynamic();
            } else {
                ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                bool foundPrivate = false;
                if (ctxOwner) {
                    Value* pv = nullptr; PropFlags pdesc;
                    if (inst->ownStoragePrivate(ctxOwner, keyStr, pv, pdesc)) {
                        result = *pv;
                        foundPrivate = true;
                    }
                }
                if (!foundPrivate) {
                    const PropFlags pdesc = inst->propFlags(keyStr);
                    if (inst->ownHas(keyStr) && !inst->propFlags(keyStr).is_local) {result = *inst->ownGet(keyStr);}
 else {
                        if (noThrow) result = Value::uninit();
                        else JC2_THROW(RuntimeError, "Property '" + keyStr + "' not found.");
                    }
                }
            }
        } else {
            if (noThrow) result = Value::uninit();
            else JC2_THROW(TypeError, "Instance does not support this indexing. Implement __getitem__.");
        }
    } else if (dims == 1) {
        Value idx = args[0];
        if (obj.isObjType(ObjType::LIST)) {
            auto list = static_cast<ObjList*>(obj.asObj());
            auto range = idx.parseIndex(static_cast<int>(list->vec.size()), noThrow != 0);
            if (!range.isSlice && range.scalarIdx == -1) result = Value::uninit();
            else if (!range.isSlice) result = list->vec[range.scalarIdx];
            else {
                ObjList* resList = GcHeap::get().allocate<ObjList>();
                resList->vec.reserve(range.sliceInfo.count);
                for (int i = 0; i < range.sliceInfo.count; ++i) {
                    resList->vec.push_back(list->vec[range.sliceInfo.start + i * range.sliceInfo.step]);
                }
                result = Value(resList);
            }
        } else if (obj.isString()) {
            ObjString* objStr = obj.asObjString();
            auto range = idx.parseIndex(static_cast<int>(objStr->charLength), noThrow != 0);
            if (!range.isSlice && range.scalarIdx == -1) result = Value::uninit();
            else if (!range.isSlice) {
                if (objStr->isAscii) {
                    char c_str[2] = { objStr->str[range.scalarIdx], '\0' };
                    result = Value(c_str);
                } else {
                    result = Value(utf8::substring(objStr->str, range.scalarIdx, 1, objStr->isAscii));
                }
            } else {
                std::string resStr;
                if (objStr->isAscii) {
                    resStr.reserve(range.sliceInfo.count);
                    for (int i = 0; i < range.sliceInfo.count; ++i) {
                        resStr += objStr->str[range.sliceInfo.start + i * range.sliceInfo.step];
                    }
                } else {
                    for (int i = 0; i < range.sliceInfo.count; ++i) {
                        resStr += utf8::substring(objStr->str, range.sliceInfo.start + i * range.sliceInfo.step, 1, false);
                    }
                }
                result = Value(resStr);
            }
        } else if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
            auto processMatGet = [&](const auto& m) -> Value {
                using MatType = std::decay_t<decltype(m)>;
                int n = (m.getRows() == 1) ? m.getCols() : ((m.getCols() == 1) ? m.getRows() : m.getRows());
                auto range = idx.parseIndex(n, noThrow != 0);
                if (!range.isSlice && range.scalarIdx == -1) return Value::uninit();
                
                if (!range.isSlice) {
                    if (m.getRows() == 1) return Value(m(0, range.scalarIdx));
                    else if (m.getCols() == 1) return Value(m(range.scalarIdx, 0));
                    else {
                        using ElemType = std::decay_t<decltype(m(0,0))>;
                        std::vector<ElemType> row(m.getCols());
                        for (int j = 0; j < m.getCols(); ++j) row[j] = m(range.scalarIdx, j);
                        return Value(MatType(1, m.getCols(), row));
                    }
                } else {
                    // 切片：返回视图（Matrix<T> 零拷贝，SymMatrix 拷贝）
                    if (m.getRows() == 1) {
                        return Value(m.view(0, 1, 1, range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count));
                    } else if (m.getCols() == 1) {
                        return Value(m.view(range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count, 0, 1, 1));
                    } else {
                        return Value(m.view(range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count, 0, 1, m.getCols()));
                    }
                }
            };
            if (obj.isObjType(ObjType::REAL_MATRIX)) result = processMatGet(static_cast<ObjRealMatrix*>(obj.asObj())->mat);
            else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) result = processMatGet(static_cast<ObjComplexMatrix*>(obj.asObj())->mat);
            else result = processMatGet(static_cast<ObjSymMatrix*>(obj.asObj())->mat);
        } else if (obj.isObjType(ObjType::DICT)) {
            if (idx.isSlice()) JC2_THROW(TypeError, "Dict does not support slice indexing.");
            auto dict = static_cast<ObjDict*>(obj.asObj());
            auto it = dict->keyMap.find(idx);
            if (it == dict->keyMap.end()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Key '" + idx.toRepr() + "' not found.");
            } else {
                result = dict->values[it->second];
            }
        } else if (obj.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(obj.asObj());
            if (!idx.isString()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Namespace keys must be strings.");
            } else {
                std::string key = idx.asString();
                auto it = ns->fields.find(key);
                if (it == ns->fields.end()) {
                    if (noThrow) result = Value::uninit();
                    else JC2_THROW(RuntimeError, "Key '" + key + "' not found in namespace.");
                } else {
                    result = *(it->second.upval->location);
                }
            }
        } else if (obj.isClass()) {
            auto cls = static_cast<ObjClass*>(obj.asObj());
            if (!idx.isString()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Class static field keys must be strings.");
            } else {
                std::string key = idx.asString();
                if (isReservedInternalName(key)) {
                    if (noThrow) result = Value::uninit();
                    else errAccessPrivateDynamic();
                } else {
                    bool foundStatic = false;
                    ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                    if (ctxOwner) {
                        const PropertyDescriptor* pd = ctxOwner->ownPrivate(key);
                        if (pd) {
                            if (pd->val.isFunctionClosure()) {
                                auto rawMethod = pd->val.asFunction();
                                result = Value(rawMethod);
                            } else {
                                result = pd->val;
                            }
                            foundStatic = true;
                        }
                    }
                    if (!foundStatic) {
                        auto c_cls = cls;
                        while (c_cls) {
                            auto it = c_cls->properties.find(key);
                            if (it != c_cls->properties.end() && !it->second.is_local) {
                                if (it->second.val.isFunctionClosure()) {
                                    auto rawMethod = it->second.val.asFunction();
                                    result = Value(rawMethod);
                                } else {
                                    result = it->second.val;
                                }
                                foundStatic = true;
                                break;
                            }
                            c_cls = c_cls->parent;
                        }
                    }
                    if (!foundStatic) {
                        if (noThrow) result = Value::uninit();
                        else JC2_THROW(RuntimeError, "Static field '" + key + "' not found in class.");
                    }
                }
            }
        } else if (obj.isSlice()) {
            if (!idx.isString()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Slice properties must be accessed with string keys.");
            } else {
                Value prop = obj.asSlice()->getProperty(idx.asString());
                if (prop.isUninit()) {
                    if (noThrow) result = Value::uninit();
                    else JC2_THROW(RuntimeError, "Property '" + idx.asString() + "' not found on slice.");
                } else {
                    result = prop;
                }
            }
        } else {
            if (noThrow) result = Value::uninit();
            else JC2_THROW(RuntimeError, "Unsupported 1D index get.");
        }
    } else if (dims == 2) {
        Value rowIdx = args[0];
        Value colIdx = args[1];
        if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
            auto processMatGet2D = [&](const auto& m) -> Value {
                auto rRange = rowIdx.parseIndex(m.getRows(), noThrow != 0);
                auto cRange = colIdx.parseIndex(m.getCols(), noThrow != 0);
                
                if ((!rRange.isSlice && rRange.scalarIdx == -1) || (!cRange.isSlice && cRange.scalarIdx == -1)) return Value::uninit();
                
                if (!rRange.isSlice && !cRange.isSlice) {
                    return Value(m(rRange.scalarIdx, cRange.scalarIdx));
                } else if (!rRange.isSlice && cRange.isSlice) {
                    return Value(m.view(rRange.scalarIdx, 1, 1, cRange.sliceInfo.start, cRange.sliceInfo.step, cRange.sliceInfo.count));
                } else if (rRange.isSlice && !cRange.isSlice) {
                    return Value(m.view(rRange.sliceInfo.start, rRange.sliceInfo.step, rRange.sliceInfo.count, cRange.scalarIdx, 1, 1));
                } else {
                    return Value(m.view(rRange.sliceInfo.start, rRange.sliceInfo.step, rRange.sliceInfo.count, cRange.sliceInfo.start, cRange.sliceInfo.step, cRange.sliceInfo.count));
                }
            };
            if (obj.isObjType(ObjType::REAL_MATRIX)) result = processMatGet2D(static_cast<ObjRealMatrix*>(obj.asObj())->mat);
            else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) result = processMatGet2D(static_cast<ObjComplexMatrix*>(obj.asObj())->mat);
            else result = processMatGet2D(static_cast<ObjSymMatrix*>(obj.asObj())->mat);
        } else {
            if (noThrow) result = Value::uninit();
            else JC2_THROW(RuntimeError, "Unsupported 2D index get.");
        }
    } else {
        JC2_THROW(RuntimeError, "Unsupported index dimensionality.");
    }

    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

// 核心索引赋值：对 obj 做 args[i] = val。原地改（引用类型）或 COW（矩阵，更新 obj 引用）。
// 不写寄存器，返回结果 obj（原地或 COW 新对象）。
uint64_t jc2_jit_index_set(uint64_t* values, uint32_t dims, uint32_t objReg) {

    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(values[0])) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value obj = Value::fromRawBits(values[0]);
    Value val = Value::fromRawBits(values[dims + 1]);
    std::vector<Value> args;
    args.reserve(dims);
    for (uint32_t i = 0; i < dims; ++i) {
        args.push_back(Value::fromRawBits(values[1 + i]));
    }
    Value result = vmIndexSetCore(vm, obj, args, val);
    CallFrame* frame = vm->getCurrentFrame();
    vm->getRegisters()[frame->registerBase + objReg] = result;
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_truthy(uint64_t val_bits) {
    Value val = Value::fromRawBits(val_bits);
    if (jc2_jit_value_is_instance(val_bits)) return jc2_jit_deopt_to_interpreter();
    return VM::activeVM->evaluateTruthiness(val) ? 1 : 0;
}

uint64_t jc2_jit_invoke(uint64_t* values, const JitInvokeInfo* info) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value* regs = vm->getRegisters();
    int base = vm->getCurrentFrame()->registerBase;
    int initialFrameCount = vm->frameCount;
    
    uint32_t total = info->argc + 1 + (info->fbType == 1 ? 1 : 0);
    for (uint32_t i = 0; i < total; ++i) {
        regs[base + info->objReg + i] = Value::fromRawBits(values[i]);
    }
    
    vm->execInvoke(info->objReg, info->argc, 0, info->icIdx, false, static_cast<int>(info->fbType), info->isPrivate != 0);
    {
        // 这次调用被登记为“产生操作”：JIT 无法驱动操作帧，撤销它并请求去优化，
        // 由解释器在同一字节码位置重新执行该 INVOKE。
        CallFrame* cf = vm->getCurrentFrame();
        if (cf && cf->operation) {
            cf->operation.reset();
            cf->operationResult.reset();
            jit::g_jit_operation_deopt = 1;
            return 0;
        }
    }
    
    if (vm->frameCount > initialFrameCount) {
        int targetDepth = initialFrameCount;
        Value res = vm->run(targetDepth);
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    } else {
        Value res = regs[base + info->objReg];
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    }
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_super_invoke(uint64_t* values, const JitSuperInvokeInfo* info) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value* regs = vm->getRegisters();
    int base = vm->getCurrentFrame()->registerBase;
    int initialFrameCount = vm->frameCount;
    
    uint32_t total = info->argc + 1;
    for (uint32_t i = 0; i < total; ++i) {
        regs[base + info->objReg + i] = Value::fromRawBits(values[i]);
    }
    
    vm->execSuperInvoke(info->objReg, info->argc, 0, info->nameIdx, false);
    
    if (vm->frameCount > initialFrameCount) {
        int targetDepth = initialFrameCount;
        Value res = vm->run(targetDepth);
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    } else {
        Value res = regs[base + info->objReg];
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    }
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_self() {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value selfCtx = vm->getCurrentFrame()->selfContext;
    if (selfCtx.isNone()) JC2_THROW(RuntimeError, "'self' accessed outside of context.");
    vm->getCurrentFrame()->jitReturnSlot = selfCtx;
    return selfCtx.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_current_closure() {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value closure(vm->getCurrentFrame()->closure);
    vm->getCurrentFrame()->jitReturnSlot = closure;
    return closure.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_upval(uint32_t uvIdx) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (!frame->closure || uvIdx >= static_cast<uint32_t>(frame->closure->upvalueCount))
        JC2_THROW(InternalError, "Invalid upvalue index.");
    Value res = vm->readUpvalue(frame->closure->upvalues[uvIdx]);
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_upval(uint32_t uvIdx, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (!frame->closure || uvIdx >= static_cast<uint32_t>(frame->closure->upvalueCount))
        JC2_THROW(InternalError, "Invalid upvalue index.");
    vm->writeUpvalue(frame->closure->upvalues[uvIdx], Value::fromRawBits(val_bits));
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_super(uint64_t obj_bits, uint32_t nameIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    
    const std::string& field = chunk->constants[nameIdx].asString();
    Value selfVal = Value::fromRawBits(obj_bits);
    if (!selfVal.isInstance()) errSuperInstanceContext();
    
    Value classVal = frame->classContext;
    if (!classVal.isClass()) errSuperClassContext();
    auto currentClass = static_cast<ObjClass*>(classVal.asObj());
    auto parentClass = currentClass->parent;
    if (!parentClass) errNoParentClass();
    
    ObjClosure* rawMethod = nullptr;
    ObjClass* ownerClass = nullptr;
    auto cls = parentClass;
    while (cls) {
        auto it = cls->properties.find(field);
        if (it != cls->properties.end() && !it->second.is_local && it->second.val.isFunctionClosure()) {
            rawMethod = it->second.val.asFunction();
            ownerClass = cls;
            break;
        }
        cls = cls->parent;
    }
    if (!rawMethod) JC2_THROW(RuntimeError, "Parent class has no method '" + field + "'.");
    
    (void)ownerClass;
    Value res(rawMethod);
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_prop(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(obj_bits)) { jit::g_jit_operation_deopt = 1; return; }
    VM* vm = VM::activeVM;
    
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        std::string keyStr = keyVal.asString();
        
        auto [setattrMethod, owner] = vm->findDunder(obj, DUNDER_SETATTR);
        if (setattrMethod) {
            inst->checkModify();
            const PropFlags pdesc = inst->propFlags(keyStr);
            if (inst->ownHas(keyStr)) {if (pdesc.is_local) errModifyPrivateProp(keyStr);
                if (pdesc.is_const) errModifyConstProp(keyStr);}

            vm->callDunder(obj, setattrMethod, owner, {keyVal, val});
        } else {
            Value oldVal = Value::none();
            const PropFlags pdesc = inst->propFlags(keyStr);
            if (inst->ownHas(keyStr)) {oldVal = *inst->ownGet(keyStr);}

            vm->invalidateJITOnContainerReplace(oldVal, val);
            inst->setProperty(keyStr, val);
        }
    } else if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
            if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                vm->invalidateJITOnContainerReplace(d->values[ic.cachedFieldIndex], val);
                d->values[ic.cachedFieldIndex] = val;
                return;
            }
        }
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            vm->invalidateJITOnContainerReplace(d->values[it->second], val);
            d->values[it->second] = val;
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(it->second);
        } else {
            vm->invalidateJITOnContainerReplace(Value::none(), val);
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(d->storageSize());
            d->set(keyVal, val);
        }
    } else if (obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        Value oldVal = Value::none();
        auto nsIt = ns->fields.find(keyVal.asString());
        if (nsIt != ns->fields.end()) oldVal = *(nsIt->second.upval->location);
        vm->invalidateJITOnContainerReplace(oldVal, val);
        ns->setField(keyVal.asString(), val);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        std::string keyStr = keyVal.asString();
        
        bool found = false;
        auto c_cls = cls;
        while (c_cls) {
            auto it = c_cls->properties.find(keyStr);
            if (it != c_cls->properties.end() && it->second.is_field_decl) {
                // 字段声明不是类成员：类上的赋值照旧新建一个 static（§2.6）
                c_cls = c_cls->parent;
                continue;
            }
            if (it != c_cls->properties.end()) {
                // ★ 类定义完成后模板冻结（§2.8）
                if (!it->second.is_static) JC2_THROW(RuntimeError, "Cannot modify frozen method template '" + keyStr + "'.");
                if (it->second.is_local) {
                    if (c_cls == cls) JC2_THROW(RuntimeError, "Cannot modify private static property '" + keyStr + "'.");
                    break;
                }
                if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot modify const static property '" + keyStr + "'.");
                vm->invalidateJITOnContainerReplace(it->second.val, val);
                it->second.val = val;
                found = true;
                break;
            }
            c_cls = c_cls->parent;
        }
        if (!found) {
            vm->invalidateJITOnContainerReplace(Value::none(), val);
            if (cls && val.isFunctionClosure() && !val.asFunction()->owner_class) val.asFunction()->owner_class = cls;
            if (cls) cls->properties[keyStr] = { val, false, false, false, true };
        }
    } else {
        JC2_THROW(RuntimeError, "Cannot set property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_dict_rest(uint64_t obj_bits, uint64_t exclude_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value obj = Value::fromRawBits(obj_bits);
    Value excludeKeysVal = Value::fromRawBits(exclude_bits);
    
    std::unordered_set<std::string> excludeKeys;
    if (excludeKeysVal.isObjType(ObjType::LIST)) {
        for (const auto& k : static_cast<ObjList*>(excludeKeysVal.asObj())->vec) {
            if (k.isString()) excludeKeys.insert(k.asString());
        }
    }
    
    ObjDict* restDict = GcHeap::get().allocate<ObjDict>();
    Value res(restDict);
    GcValueGuard guard(res);
    
    if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            if (k.isString() && excludeKeys.count(k.asString())) continue;
            restDict->set(k, v);
        }
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
        if (prop.is_local) return;
        if (isReservedInternalName(k)) return;
        if (excludeKeys.count(k)) return;
        restDict->set(Value(k), prop.val);
    });
    } else if (obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        for (const auto& [k, field] : ns->fields) {
            if (excludeKeys.count(k)) continue;
            restDict->set(Value(k), *(field.upval->location));
        }
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            for (const auto& [k, prop] : cls->properties) {
                if (prop.is_local) continue;
                if (isReservedInternalName(k)) continue;
                if (excludeKeys.count(k)) continue;
                if (restDict->keyMap.find(Value(k)) == restDict->keyMap.end()) {
                    restDict->set(Value(k), prop.val);
                }
            }
            cls = cls->parent;
        }
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_assign_global(uint32_t slot, uint64_t src_bits) {
    JIT_CALLOUT_TRY
    Value src = Value::fromRawBits(src_bits);
    VM::activeVM->setGlobalSlot(slot, src);
    JIT_CALLOUT_CATCH_VOID
}


}  // namespace jc

