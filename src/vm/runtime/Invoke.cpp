#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "jit/runtime/Deoptimization.h"
#include "memory/GcHeap.h"

namespace jc {

void VM::execInvoke(int a, int b, int kwArgc, uint32_t icIdx, bool isTailCall, int fbType, bool isPrivate, int opIp) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    if (isTailCall) closeUpvalues(currentFrame->registerBase);
    InlineCache& ic = const_cast<InlineCache&>(currentFrame->function->chunk.inlineCaches.data()[icIdx]);
    uint32_t nameIdx = ic.nameIdx;
    Value keyVal = currentFrame->function->chunk.constants.data()[nameIdx];
    
    int argc = b;
    const Value& obj = registers[currentFrame->registerBase + a];

    ObjClosure* method = nullptr;
    ObjClass* owningClass = nullptr;
    ObjClass* nativeProto = nullptr;
    BuiltinType objBt = BuiltinType::UNKNOWN;

    const std::string& methodName = keyVal.asString();

    if (hasOverrideInvoke) {
        hasOverrideInvoke = false;
        Value fv = overrideInvokeValue;
        ObjClass* owner = overrideInvokeOwner;
        overrideInvokeValue = Value::none();
        overrideInvokeOwner = nullptr;
        if (fv.isFunctionClosure()) {
            method = fv.asFunction();
            owningClass = owner;
            goto invoke_method;
        }
        registers[currentFrame->registerBase + a] = fv;
        execCall(a, b, kwArgc, a, isTailCall);
        return;
    }

    if (isPrivate) {
        // 私有派发的词法定义类：闭包定义时所在类（trait 定义的 local 方法即 trait 自身）
        ObjClass* lexical = currentFrame->closure ? currentFrame->closure->owner_class : nullptr;
        if (obj.isInstance()) {
            auto inst = obj.asInstance();
            ObjClass* owner = currentFrame->classContext.isClass() ? static_cast<ObjClass*>(currentFrame->classContext.asObj()) : nullptr;
            if (!owner) JC2_THROW(RuntimeError, "Cannot access private method outside of class context.");
            
            Value* pdv = nullptr; PropFlags pdf;
            ObjClass* foundIn = nullptr;
            if (!findPrivateMember(owner, inst, methodName, pdv, pdf, lexical, &foundIn)) {
                JC2_THROW(RuntimeError, "Private method '" + methodName + "' is not accessible on this receiver.");
            }
            Value fv = *pdv;
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = foundIn ? foundIn : owner;   // ★ 绑定到真正定义该成员的类
                goto invoke_method;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        } else if (obj.isClass()) {
            ObjClass* owner = currentFrame->classContext.isClass()
                ? static_cast<ObjClass*>(currentFrame->classContext.asObj())
                : static_cast<ObjClass*>(obj.asObj());
            
            Value* pdv = nullptr; PropFlags pdf;
            ObjClass* foundIn = nullptr;
            if (!findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), methodName, pdv, pdf, lexical, &foundIn)) {
                JC2_THROW(RuntimeError, "Private static method '" + methodName + "' is not accessible on this receiver.");
            }
            Value fv = *pdv;
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = foundIn ? foundIn : owner;
                goto invoke_method;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        }
        JC2_THROW(RuntimeError, "Cannot invoke private method on this type.");
    }

    if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
    else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
    else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
    else if (obj.isString()) objBt = BuiltinType::STRING;
    else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
    else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
    else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            if (!inst->ownHas(methodName)) {
                method = ic.cachedMethod;
                owningClass = ic.cachedClass;
                goto invoke_method;
            }
        }
    } else if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
        // ★ 读与调用必须是同一条名字解析顺序（docs/OOP_MODEL_DESIGN.md §2.1）：
        //   字典的键就是它"自己的袋子"，优先于原型成员，因此键命中时不能走原型缓存。
        bool shadowed = false;
        if (objBt == BuiltinType::DICT) {
            auto d = static_cast<ObjDict*>(obj.asObj());
            shadowed = d->keyMap.find(keyVal) != d->keyMap.end();
        }
        if (!shadowed) {
            method = ic.cachedMethod;
            owningClass = ic.cachedClass;
            goto invoke_method;
        }
    }

    // ★ 自己的袋子优先：字典的键先于原生原型
    if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            Value fv = d->values[it->second];
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall, obj);
                return;
            }
        }
    }

    if (objBt == BuiltinType::LIST) nativeProto = listProto;
    else if (objBt == BuiltinType::DICT) nativeProto = dictProto;
    else if (objBt == BuiltinType::SET) nativeProto = setProto;
    else if (objBt == BuiltinType::STRING) nativeProto = stringProto;
    else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = matrixProto;
        if (!nativeProto && obj.isTask()) nativeProto = taskProto;

    if (!method && nativeProto) {
        auto it = nativeProto->properties.find(methodName);
        if (it != nativeProto->properties.end() && !it->second.is_local) {
            Value fv = it->second.val;
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = nativeProto;
                ic.cachedBuiltinType = objBt;
                ic.cachedMethod = method;
                ic.cachedClass = owningClass;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        }
    }

    if (!method && obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        auto it = ns->fields.find(keyVal.asString());
        if (it != ns->fields.end()) {
            Value fv = *(it->second.upval->location);
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        }
        if (!method && namespaceProto) {
            auto pit = namespaceProto->properties.find(methodName);
            if (pit != namespaceProto->properties.end() && !pit->second.is_local &&
                pit->second.val.isFunctionClosure()) {
                method = pit->second.val.asFunction();
                owningClass = namespaceProto;
            }
        }
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            const PropertyDescriptor* pit = cls->findStatic(methodName);
            // ★ 类上只有 static 域：实例成员模板不从类上取（docs/OOP_MODEL_DESIGN.md §2.6）
            if (pit && !pit->is_local && pit->is_static) {
                Value fv = pit->val;
                if (fv.isFunctionClosure()) {
                    method = fv.asFunction();
                    owningClass = cls;
                } else {
                    registers[currentFrame->registerBase + a] = fv;
                    execCall(a, b, kwArgc, a, isTailCall);
                    return;
                }
                break;
            }
            cls = cls->parent;
        }
        if (!method && classProto) {
            auto pit = classProto->properties.find(methodName);
            if (pit != classProto->properties.end() && !pit->second.is_local &&
                pit->second.val.isFunctionClosure()) {
                method = pit->second.val.asFunction();
                owningClass = classProto;
            }
        }
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        bool foundInField = false;

        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            if (!inst->ownHas(methodName)) {
                method = ic.cachedMethod;
                owningClass = ic.cachedClass;
                goto invoke_method;
            }
        }

        const PropFlags pdesc = inst->propFlags(methodName);
        if (inst->ownHas(methodName) && !inst->propFlags(methodName).is_local) {Value fv = *inst->ownGet(methodName);
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = inst->classDef;
                foundInField = true;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }}


        if (!foundInField) {
            auto c = inst->classDef;
            while (c) {
                const PropertyDescriptor* cit = c->ownMember(methodName);
                if (cit && !cit->is_local && !cit->is_static && cit->val.isFunctionClosure()) {
                    method = cit->val.asFunction();
                    owningClass = c;
                    // 快照之后类上新增的成员还没落到这个实例的槽位里，查到就补一份
                    if (c == inst->classDef) inst->putToClassSlot(methodName, cit->val);
                    break;
                }
                c = c->parent;
            }
            
            if (method) {
                ic.cachedClassId = inst->classDef->classId;
                ic.cachedMethod = method;
                ic.cachedClass = owningClass;
            }

            if (!method && instanceProto) {
                auto pit = instanceProto->properties.find(methodName);
                if (pit != instanceProto->properties.end() && !pit->second.is_local &&
                    pit->second.val.isFunctionClosure()) {
                    method = pit->second.val.asFunction();
                    owningClass = instanceProto;
                }
            }

            if (!method) {
                auto [getattrMethod, owner] = findDunder(obj, "__getattr__");
                if (getattrMethod) {
                    std::vector<Value> args = { keyVal };
                    if (opIp >= 0 && getattrMethod->isBytecode()) {
                        int depth = -1;
                        if (scheduleProtocolDunder(obj, getattrMethod, owner, args, -1,
                                                   ProtocolContinuation::InvokeGetattr,
                                                   depth, opIp, -1, 1, kwArgc)) {
                            return;
                        }
                    }
                    Value fv = callDunder(obj, getattrMethod, owner, args);
                    if (fv.isFunctionClosure()) {
                        method = fv.asFunction();
                        owningClass = inst->classDef;
                    } else {
                        registers[currentFrame->registerBase + a] = fv;
                        execCall(a, b, kwArgc, a, isTailCall);
                        return;
                    }
                }
            }
        }
    }

invoke_method:
    if (!method) {
        if (fbType == 1) {
            // ★ 接收者只进隐藏通道 self，不占实参位。
            //   注意 obj 是 registers[a] 的引用，写回被调者之前必须先把它复制出来。
            Value recv = obj;
            registers[currentFrame->registerBase + a] = registers[currentFrame->registerBase + a + 1 + argc];
            execCall(a, argc, kwArgc, a, isTailCall, recv);
            return;
        }
        
        if (ic.cachedGlobalSlot == -4) {
            std::vector<Value> argsVec;
            if (kwArgc > 0) {
                ic.cachedGlobalSlot = -1;
            } else {
                argsVec.reserve(argc);
                for (int i = 0; i < argc; ++i) {
                    argsVec.push_back(registers[currentFrame->registerBase + a + 1 + i]);
                }
                pendingCallRefs.clear();
                auto& fn = std::any_cast<NativeCallable&>(ic.cachedNativeFn);
                registers[currentFrame->registerBase + a] = fn(argsVec);
                return;
            }
        }
        
        if (ic.cachedGlobalSlot >= 0) {
            if (globals[ic.cachedGlobalSlot].isFunctionClosure() || globals[ic.cachedGlobalSlot].isType() || globals[ic.cachedGlobalSlot].isClass()) {
                Value recv = obj;
                registers[currentFrame->registerBase + a] = globals[ic.cachedGlobalSlot];
                execCall(a, argc, kwArgc, a, isTailCall, recv);
                return;
            }
        } else {
            auto gIt = globalNames.find(methodName);
            if (gIt != globalNames.end() && (globals[gIt->second].isFunctionClosure() || globals[gIt->second].isType() || globals[gIt->second].isClass())) {
                ic.cachedGlobalSlot = gIt->second;
                Value recv = obj;
                registers[currentFrame->registerBase + a] = globals[gIt->second];
                execCall(a, argc, kwArgc, a, isTailCall, recv);
                return;
            }
        }

        auto nIt = nativeBuiltins.find(methodName);
        if (nIt != nativeBuiltins.end()) {
            // 显式实参的 arity 预检（错误信息与旧路径一致；关键字实参交给闭包自身检查）
            if (kwArgc == 0) {
                auto ait = builtinArity.find(methodName);
                if (ait != builtinArity.end() && !ait->second.empty() && ait->second.find(argc) == ait->second.end()) {
                    std::string expected;
                    for (auto aIt = ait->second.begin(); aIt != ait->second.end(); ++aIt) {
                        if (aIt != ait->second.begin()) expected += " or ";
                        expected += std::to_string(*aIt);
                    }
                    JC2_THROW(RuntimeError, "Function '" + methodName + "' expects " + expected + " arguments, got " + std::to_string(argc) + ".");
                }
            }

            // ★ 接收者进隐藏 self 通道，不占实参位（与上面「已物化全局」和「关键字实参」两条分支一致）。
            //   旧代码在这里把接收者 push 成第 0 个实参，于是 `cas.sin(10)`（cas 无 sin 字段，
            //   落到本兜底）会调用 sin(<namespace cas>, 10) → args[0].asFloat() 抛
            //   "Expected a real number."；而 arity 预检只数显式实参，两处口径本就矛盾。
            {
                Value closureVal = getBuiltinClosure(methodName);
                Value recv = obj;
                registers[currentFrame->registerBase + a] = closureVal;
                execCall(a, argc, kwArgc, a, isTailCall, recv);
                return;
            }
        }
        
        // 说明：这里**不做**「按类名兜底解析私有成员」的尝试。私有调用完全由编译期决定：
        // `self.name()` 只在 name 属于当前类/trait body 声明的 local 成员时才编译成
        // INVOKE_PRIVATE，因此私有解析严格遵循词法作用域。`trait Deep with LA` 的 body 在
        // LA 被组合进来之前就已编译，其中的 `self.tg()` 是普通调用，LA 的私有 `tg` 对它
        // 不可见 —— 这是词法作用域的正确结果，而不是需要兜底的缺陷（要跨层复用私有逻辑，
        // 应在声明它的 trait 自己体内调用，或把该逻辑提升为非私有成员）。
        JC2_THROW(RuntimeError, "Cannot invoke method '" + methodName + "' on this type.");
    }

    if (method->isBytecode()) {
        auto& fnDef = compiledFunctions[method->compiledFnIndex];
        
        int posArgc = argc - 2 * kwArgc;
        // ★ 帧基址与参数基址解耦（同 execCall）。
        int callerWindow = currentFrame->function
            ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
        int newBase = isTailCall ? currentFrame->registerBase
                                 : currentFrame->registerBase + callerWindow;
        int newTotalCount = fnDef->localCount + fnDef->refCount;
        PendingFrameGuard pfg(this, newBase, newTotalCount);

        int effectivePosArgc = posArgc;
        std::vector<Value> alignedArgs = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + a + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault, &effectivePosArgc);
                
        for (int i = 0; i < fnDef->arity; ++i) {
            if (alignedArgs[i].isUninit()) {
                JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(fnDef->arity) + " arguments.");
            }
        }
        if (fnDef->restName.empty() && static_cast<size_t>(effectivePosArgc) > static_cast<size_t>(fnDef->maxArity)) {
            JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects at most " + std::to_string(fnDef->maxArity) + " arguments.");
        }
                
        int totalArgc = static_cast<int>(alignedArgs.size());

        for (int i = 0; i < totalArgc; ++i) {
            registers[newBase + i] = alignedArgs[i];
        }
        for (int i = totalArgc; i < fnDef->maxArity; ++i) {
            registers[newBase + i] = Value::uninit();
        }

        int paramSlotCount = fnDef->maxArity + (fnDef->restName.empty() ? 0 : 1) + static_cast<int>(fnDef->kwargNames.size()) + (fnDef->kwargsName.empty() ? 0 : 1);
            for (int i = paramSlotCount; i < fnDef->localCount; ++i) {
            registers[newBase + i] = Value::none();
        }

        if (isTailCall) {
            runDefersDownTo(currentFrame->deferBase);
            int oldTotalCount = currentFrame->function->localCount + currentFrame->function->refCount;
            while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
                exceptionHandlers.pop_back();
            }
            closeUpvalues(currentFrame->registerBase);
            profileFrameEnd(currentFrame);
            currentFrame->function = fnDef.get();
            currentFrame->chunk = &fnDef->chunk;
            currentFrame->ip = 0;
            currentFrame->closure = method;
            currentFrame->selfContext = obj;
            currentFrame->classContext = owningClass ? Value(owningClass) : Value::none();
            
            populateRefParams(*currentFrame, fnDef.get());
            profileFrameStart(currentFrame);
            
            for (int i = newTotalCount; i < oldTotalCount; ++i) {
                registers[newBase + i] = Value::none();
            }
            return;
        }
        
        CallFrame newFrame;
        newFrame.function = fnDef.get();
        newFrame.chunk = &fnDef->chunk;
        newFrame.ip = 0;
        newFrame.registerBase = newBase;
        newFrame.returnRegister = a;
        newFrame.deferBase = static_cast<int>(deferStack.size());
        newFrame.closure = method;
        newFrame.selfContext = obj;
        newFrame.classContext = owningClass ? Value(owningClass) : Value::none();
        
        populateRefParams(newFrame, fnDef.get());
        
        if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
        profileFrameStart(&newFrame);
        frames[frameCount++] = newFrame;
    } else if (method->isNative()) {
        int posArgc = argc - 2 * kwArgc;
        std::vector<Value> args;
        
        // ★ 统一调用约定
        bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
        if (kwArgc > 0 || hasRest) {
            if (method->paramNames.empty() && method->restName.empty() && method->kwargNames.empty() && method->kwargsName.empty()) {
                JC2_THROW(TypeError, "Native method '" + methodName + "' does not support keyword arguments.");
            }
            args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + a + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
            
            for (int i = 0; i < static_cast<int>(method->minArgs()); ++i) {
                if (args[i].isUninit()) {
                    JC2_THROW(RuntimeError, "Method '" + methodName + "' requires at least " + std::to_string(method->minArgs()) + " arguments.");
                }
            }
        } else {
            args.reserve(argc);
            for (int i = 0; i < argc; ++i) {
                args.push_back(registers[currentFrame->registerBase + a + 1 + i]);
            }
        }

        int totalArgc = static_cast<int>(args.size());
        if (method->restName.empty()) {
            if (totalArgc < static_cast<int>(method->minArgs()) || totalArgc > static_cast<int>(method->maxArgs())) {
                JC2_THROW(RuntimeError, "Method '" + methodName + 
                    "' expects " + std::to_string(method->minArgs()) + " to " + 
                    std::to_string(method->maxArgs()) + " arguments, got " + 
                    std::to_string(totalArgc) + ".");
            }
        }

        method->padOptionalArgs(args);

        // ★ 原生方法的 operation factory：登记过工厂的方法，这次调用压入操作帧并由
        //   run 循环驱动；未登记的直接执行可调用体。路由依据是注册表，不是标志位。
        auto factoryIt = nativeOperationFactories.find(method);
        if (factoryIt != nativeOperationFactories.end()) {
            auto op = factoryIt->second(obj, args);
            if (op) {
                op->sinkRegister = a;
                op->resumeIp = currentFrame->ip;
                currentFrame->operation = std::move(op);
                return;
            }
        }

        helpers::nativeSelfStack.push_back(obj);
        helpers::nativeClassStack.push_back(owningClass ? Value(owningClass) : Value::none());
        pendingCallRefs.clear();
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            registers[currentFrame->registerBase + a] = fn(args);
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
    }
}

void VM::execSuperInvoke(int a, int b, int kwArgc, uint32_t nameIdx, bool isTailCall) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    if (isTailCall) closeUpvalues(currentFrame->registerBase);
    const std::string& methodName = currentFrame->function->chunk.constants.data()[nameIdx].asString();
    const Value& selfVal = registers[currentFrame->registerBase + a];
    int argc = b;
    
    if (!selfVal.isInstance()) errSuperInstanceContext();
    auto inst = selfVal.asInstance();
    
    Value classVal = currentFrame->classContext;
    if (!classVal.isClass()) errSuperClassContext();
    auto currentClass = static_cast<ObjClass*>(classVal.asObj());
    auto parentClass = currentClass->parent;
    if (!parentClass) errNoParentClass();
    
    ObjClosure* method = nullptr;
    ObjClass* owningClass = nullptr;
    // ★ 生命周期钩子不在成员表里：super.init / super.finalize 取父类链上的槽位
    if (methodName == JC2_USER_INIT_NAME) {
        method = parentClass->findInitUp();
        owningClass = parentClass;
    } else if (methodName == "<finalize>") {
        method = parentClass->findFinalizeUp(&owningClass);
    } else {
        auto c = parentClass;
        while (c) {
            const PropertyDescriptor* pit = c->ownMember(methodName);
            if (pit && !pit->is_local && pit->val.isFunctionClosure()) {
                method = pit->val.asFunction();
                owningClass = c;
                break;
            }
            c = c->parent;
        }
    }
    if (!method) JC2_THROW(RuntimeError, "Parent class has no method '" + methodName + "'.");
    
    if (method->isBytecode()) {
        auto& fnDef = compiledFunctions[method->compiledFnIndex];
        
        int totalArgc = argc;
        // ★ 帧基址与参数基址解耦（同 execCall）。
        int callerWindow = currentFrame->function
            ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
        int newBase = isTailCall ? currentFrame->registerBase
                                 : currentFrame->registerBase + callerWindow;
        int newTotalCount = fnDef->localCount + fnDef->refCount;
        PendingFrameGuard pfg(this, newBase, newTotalCount);

        if (!fnDef->restName.empty()) {
            int fixedMax = fnDef->maxArity;
            if (totalArgc < fnDef->arity) {
                JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(fnDef->arity) + " arguments.");
            }
            ObjList* restList = GcHeap::get().allocate<ObjList>();
            if (totalArgc > fixedMax) {
                int restCount = totalArgc - fixedMax;
                restList->vec.reserve(restCount);
                for (int j = 0; j < restCount; j++) {
                    restList->vec.push_back(registers[currentFrame->registerBase + a + 1 + fixedMax + j]);
                }
            }
            
            for (int i = 0; i < std::min(totalArgc, fixedMax); ++i) {
                registers[newBase + i] = registers[currentFrame->registerBase + a + 1 + i];
            }
            for (int i = totalArgc; i < fixedMax; ++i) {
                registers[newBase + i] = Value::uninit();
            }
            registers[newBase + fixedMax] = Value(restList);
        } else {
            if (totalArgc < fnDef->arity || totalArgc > fnDef->maxArity) {
                JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects " + std::to_string(fnDef->arity) + " to " + std::to_string(fnDef->maxArity) + " arguments, got " + std::to_string(totalArgc) + ".");
            }
            for (int i = 0; i < totalArgc; ++i) {
                registers[newBase + i] = registers[currentFrame->registerBase + a + 1 + i];
            }
            for (int i = totalArgc; i < fnDef->maxArity; ++i) {
                registers[newBase + i] = Value::uninit();
            }
        }

        int paramSlotCount = fnDef->maxArity + (fnDef->restName.empty() ? 0 : 1) + static_cast<int>(fnDef->kwargNames.size()) + (fnDef->kwargsName.empty() ? 0 : 1);
            for (int i = paramSlotCount; i < fnDef->localCount; ++i) {
            registers[newBase + i] = Value::none();
        }

        if (isTailCall) {
            runDefersDownTo(currentFrame->deferBase);
            int oldTotalCount = currentFrame->function->localCount + currentFrame->function->refCount;
            while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
                exceptionHandlers.pop_back();
            }
            closeUpvalues(currentFrame->registerBase);
            profileFrameEnd(currentFrame);
            currentFrame->function = fnDef.get();
            currentFrame->chunk = &fnDef->chunk;
            currentFrame->ip = 0;
            currentFrame->closure = method;
            currentFrame->selfContext = Value(inst);
            currentFrame->classContext = Value(owningClass);
            
            populateRefParams(*currentFrame, fnDef.get());
            profileFrameStart(currentFrame);
            
            for (int i = newTotalCount; i < oldTotalCount; ++i) {
                registers[newBase + i] = Value::none();
            }
            return;
        }
        
        CallFrame newFrame;
        newFrame.function = fnDef.get();
        newFrame.chunk = &fnDef->chunk;
        newFrame.ip = 0;
        newFrame.registerBase = newBase;
        newFrame.returnRegister = a;
        newFrame.deferBase = static_cast<int>(deferStack.size());
        newFrame.closure = method;
        newFrame.selfContext = Value(inst);
        newFrame.classContext = Value(owningClass);
        
        populateRefParams(newFrame, fnDef.get());
        
        if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
        profileFrameStart(&newFrame);
        frames[frameCount++] = newFrame;
    } else if (method->isNative()) {
        int posArgc = argc - 2 * kwArgc;
        std::vector<Value> args;
        
        // ★ 统一调用约定
        bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
        if (kwArgc > 0 || hasRest) {
            if (method->paramNames.empty() && method->restName.empty() && method->kwargNames.empty() && method->kwargsName.empty()) {
                JC2_THROW(TypeError, "Native super method '" + methodName + "' does not support keyword arguments.");
            }
            args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + a + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
            
            for (int i = 0; i < static_cast<int>(method->minArgs()); ++i) {
                if (args[i].isUninit()) {
                    JC2_THROW(RuntimeError, "Super method '" + methodName + "' requires at least " + std::to_string(method->minArgs()) + " arguments.");
                }
            }
        } else {
            args.reserve(argc);
            for (int i = 0; i < argc; ++i) {
                args.push_back(registers[currentFrame->registerBase + a + 1 + i]);
            }
        }

        int totalArgc = static_cast<int>(args.size());
        if (method->restName.empty()) {
            if (totalArgc < static_cast<int>(method->minArgs()) || totalArgc > static_cast<int>(method->maxArgs())) {
                JC2_THROW(RuntimeError, "Super method '" + methodName + 
                    "' expects " + std::to_string(method->minArgs()) + " to " + 
                    std::to_string(method->maxArgs()) + " arguments, got " + 
                    std::to_string(totalArgc) + ".");
            }
        }

        method->padOptionalArgs(args);

        helpers::nativeSelfStack.push_back(Value(inst));
        helpers::nativeClassStack.push_back(Value(owningClass));
        pendingCallRefs.clear();
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            registers[currentFrame->registerBase + a] = fn(args);
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
    }
}

int VM::pushInvocationFrame(const Invocation& invocation) {
    const int fnIdx = invocation.fnIdx;
    const std::vector<Value>& args = invocation.args;
    ObjClosure* closure = invocation.closure;
    const Value explicitSelf = invocation.self;
    const Value explicitClass = invocation.ownerClass;
    auto& fnDef = compiledFunctions[fnIdx];
    CallFrame newFrame;
    newFrame.function = fnDef.get();
    newFrame.chunk = &fnDef->chunk;
    newFrame.ip = 0;
    
    int newBase = 0;
    if (frameCount > 0) {
        CallFrame* currentFrame = &frames[frameCount - 1];
        newBase = currentFrame->registerBase + currentFrame->function->localCount + currentFrame->function->refCount;
    }
    
    int newTotalCount = fnDef->localCount + fnDef->refCount;
    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    newFrame.registerBase = newBase;
    newFrame.returnRegister = (invocation.sink.kind == ReturnSink::Kind::Register)
                                  ? invocation.sink.registerIndex : -1;
    newFrame.deferBase = static_cast<int>(deferStack.size());
    newFrame.closure = closure;
    newFrame.selfContext = explicitSelf;
    newFrame.continuation = invocation.continuation;
    newFrame.continuationResumeIp = invocation.continuationResumeIp;
    newFrame.continuationResumeRegister = invocation.continuationResumeRegister;
    newFrame.continuationSign = invocation.continuationSign;
    newFrame.continuationKwArgc = invocation.continuationKwArgc;
    newFrame.continuationOwner = invocation.continuationOwner;
    newFrame.continuationSpread = invocation.continuationSpread;
    newFrame.continuationCompareOp = invocation.continuationCompareOp;
    // ★ classContext 走词法来源：调用方显式类上下文优先，否则使用闭包定义类。
    newFrame.classContext = (explicitClass.isNone() && closure && closure->owner_class)
        ? Value(closure->owner_class) : explicitClass;
    
    std::vector<Value> actualArgs = args;
    
    int totalArgc = static_cast<int>(actualArgs.size());

    if (!fnDef->restName.empty()) {
        int fixedMax = fnDef->maxArity;
        if (totalArgc < fnDef->arity) {
            int expected = closure && fnDef->arity;
            if (expected < 0) expected = 0;
            JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(expected) + " arguments.");
        }
        ObjList* restList = GcHeap::get().allocate<ObjList>();
        if (totalArgc > fixedMax) {
            int restCount = totalArgc - fixedMax;
            restList->vec.reserve(restCount);
            for (int j = 0; j < restCount; j++) {
                restList->vec.push_back(actualArgs[fixedMax + j]);
            }
        }
        
        for (int i = 0; i < std::min(totalArgc, fixedMax); ++i) {
            registers[newBase + i] = actualArgs[i];
        }
        for (int i = totalArgc; i < fixedMax; ++i) {
            registers[newBase + i] = Value::uninit();
        }
        registers[newBase + fixedMax] = Value(restList);
    } else {
        if (totalArgc < fnDef->arity || totalArgc > fnDef->maxArity) {
            int expMin = closure && fnDef->arity;
            int expMax = closure && fnDef->maxArity;
            if (expMin < 0) expMin = 0;
            if (expMax < 0) expMax = 0;
            int gotArgs = closure && totalArgc;
            if (gotArgs < 0) gotArgs = 0;
            JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects " + std::to_string(expMin) + " to " + std::to_string(expMax) + " arguments, got " + std::to_string(gotArgs) + ".");
        }
        for (int i = 0; i < totalArgc; ++i) {
            registers[newBase + i] = actualArgs[i];
        }
        for (int i = totalArgc; i < fnDef->maxArity; ++i) {
            registers[newBase + i] = Value::uninit();
        }
    }

    int paramSlotCount = fnDef->maxArity + (fnDef->restName.empty() ? 0 : 1) + static_cast<int>(fnDef->kwargNames.size()) + (fnDef->kwargsName.empty() ? 0 : 1);
            for (int i = paramSlotCount; i < fnDef->localCount; ++i) {
        registers[newBase + i] = Value::none();
    }
    
    populateRefParams(newFrame, fnDef.get());
    
    profileFrameStart(&newFrame);
    frames[frameCount++] = newFrame;
    return frameCount - 1;
}

Value VM::invoke(const Invocation& invocation) {
    const int fnIdx = invocation.fnIdx;
    auto& fnDef = compiledFunctions[fnIdx];
    const int targetDepth = pushInvocationFrame(invocation);
    const int newBase = frames[targetDepth].registerBase;

    if (!scriptCanSuspend && runningTask == mainTaskRef && jitEntryPoints.count(fnIdx) && jitEntryPoints[fnIdx] != nullptr) {
        typedef uint64_t (*JitFunc)(Value*);
        JitFunc func = reinterpret_cast<JitFunc>(jitEntryPoints[fnIdx]);
        jit::g_jc2_jit_deoptimized = false;
        uint64_t retBits = func(&registers[newBase]);
        if (jit::g_jc2_jit_deoptimized) {
            jit::g_jc2_jit_deoptimized = false;
            // 去优化：状态已由 jc2_jit_deoptimize 恢复，直接继续解释执行
            jitEntryPoints[fnIdx] = nullptr;
            jitCompiledCode.erase(fnIdx);
            fnDef->callCount = 0;
            if (jit::g_jit_pending_exception) {
                jit::g_jit_pending_exception = 0;
                Value exVal = jit_exception_value;
                jit_exception_value = Value::none();
                throw ValueException(exVal);
            }
            // Fall through to run() below
        } else {
            Value retVal = Value::fromRawBits(retBits);
                
            CallFrame* f = &frames[frameCount - 1];
            profileFrameEnd(f);
            int clearBase = f->registerBase;
            int clearCount = f->function->localCount + f->function->refCount;
            for (int i = 0; i < clearCount; ++i) {
                registers[clearBase + i] = Value::none();
            }
            f->selfContext = Value::none();
            f->classContext = Value::none();
            f->jitReturnSlot = Value::none();
            f->closure = nullptr;
            f->refParamsBase = -1;
            frameCount--;
                
            return retVal;
        }
    }

    try {
        return run(targetDepth);
    } catch (...) {
        while (frameCount > targetDepth) {
            CallFrame* f = &frames[frameCount - 1];
            profileFrameEnd(f);
            int clearBase = f->registerBase;
            int clearCount = f->function->localCount + f->function->refCount;
            for (int i = 0; i < clearCount; ++i) {
                registers[clearBase + i] = Value::none();
            }
            f->selfContext = Value::none();
            f->classContext = Value::none();
            f->jitReturnSlot = Value::none();
            f->closure = nullptr;
            f->refParamsBase = -1;
            frameCount--;
        }
        throw;
    }
}

Value VM::callVMFunction(int fnIdx, const std::vector<Value>& args, ObjClosure* closure, Value explicitSelf, Value explicitClass) {
    Invocation invocation;
    invocation.fnIdx = fnIdx;
    invocation.closure = closure;
    invocation.self = explicitSelf;
    invocation.ownerClass = explicitClass;
    invocation.args = args;
    invocation.sink = ReturnSink{};
    return invoke(invocation);
}

}  // namespace jc

