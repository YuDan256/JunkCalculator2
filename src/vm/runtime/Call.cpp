#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "jit/runtime/Deoptimization.h"
#include "memory/GcHeap.h"

namespace jc {

std::vector<Value> VM::alignArguments(int posArgc, int kwArgc, Value* argsBase, const std::vector<std::string>& paramNames, const std::string& restName, const std::vector<std::string>& kwargNames, const std::string& kwargsName, Value explicitSelf, const std::vector<bool>& kwargHasDefault, int* outPosArgc) {
    // ★ 展开解包（...list 位置解包、...dict 关键字解包）
    std::vector<Value> expandedStorage;
    {
        std::vector<Value> spreadPos, spreadKwNames, spreadKwVals;
        bool anySpread = false;
        for (int i = 0; i < posArgc; ++i) {
            if (argsBase[i].isSpread()) {
                anySpread = true;
                auto* sp = static_cast<ObjSpread*>(argsBase[i].asObj());
                if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in positional position.");
                if (!helpers::spreadPositional(sp->value, spreadPos)) {
                    JC2_THROW(TypeError, "positional spread expects a list, set, matrix, string, or an instance with __unpack__().");
                }
            } else {
                spreadPos.push_back(argsBase[i]);
            }
        }
        for (int i = 0; i < kwArgc; ++i) {
            Value kwNameVal = argsBase[posArgc + i * 2];
            Value kwVal = argsBase[posArgc + i * 2 + 1];
            if (kwNameVal.isSpread()) {
                anySpread = true;
                auto* sp = static_cast<ObjSpread*>(kwNameVal.asObj());
                if (!sp->isKeyword) JC2_THROW(TypeError, "positional spread not allowed in keyword position.");
                Value kwDictVal = kwVal;
                std::unique_ptr<GcValueGuard> upGuard;
                if (!kwDictVal.isObjType(ObjType::DICT)) {
                    if (!kwDictVal.isInstance()) JC2_THROW(TypeError, "keyword spread expects a dict or an instance with __mapping__().");
                    auto [upMethod, upOwner] = findDunder(kwDictVal, "__mapping__");
                    if (!upMethod) JC2_THROW(TypeError, "keyword spread expects a dict or an instance with __mapping__().");
                    kwDictVal = callDunder(kwDictVal, upMethod, upOwner, {});
                    if (!kwDictVal.isObjType(ObjType::DICT)) JC2_THROW(TypeError, "__mapping__() must return a dict for keyword spread.");
                    upGuard = std::make_unique<GcValueGuard>(kwDictVal);
                }
                for (const auto& [k, v] : static_cast<ObjDict*>(kwDictVal.asObj())->entries()) {
                    if (!k.isString()) JC2_THROW(TypeError, "keyword spread key must be a string.");
                    spreadKwNames.push_back(k);
                    spreadKwVals.push_back(v);
                }
            } else {
                spreadKwNames.push_back(kwNameVal);
                spreadKwVals.push_back(kwVal);
            }
        }
        if (anySpread) {
            expandedStorage.reserve(spreadPos.size() + spreadKwNames.size() * 2);
            for (auto& v : spreadPos) expandedStorage.push_back(v);
            for (size_t i = 0; i < spreadKwNames.size(); ++i) {
                expandedStorage.push_back(spreadKwNames[i]);
                expandedStorage.push_back(spreadKwVals[i]);
            }
            argsBase = expandedStorage.data();
            posArgc = static_cast<int>(spreadPos.size());
            kwArgc = static_cast<int>(spreadKwNames.size());
        }
    }
    if (outPosArgc) *outPosArgc = posArgc; // ★ 展开后的位置参数个数
    
    std::vector<Value> alignedArgs;
    int totalExpected = static_cast<int>(paramNames.size());
    
    int posSlot = totalExpected;
    int restSlot = restName.empty() ? -1 : posSlot;
    int kwStart = posSlot + (restName.empty() ? 0 : 1);
    int kwargSlot = kwStart + static_cast<int>(kwargNames.size());
    
    alignedArgs.resize(kwargSlot + (kwargsName.empty() ? 0 : 1), Value::uninit());
    
    int dstIdx = 0;
    if (!explicitSelf.isNone()) {
        if (totalExpected > 0) {
            alignedArgs[0] = explicitSelf;
            dstIdx = 1;
        }
    }
    
    int fillCount = std::min(posArgc, totalExpected - dstIdx);
    for (int i = 0; i < fillCount; ++i) {
        alignedArgs[dstIdx + i] = argsBase[i];
    }
    
    // 多余位置参数（无 rest 时）
    if (restName.empty() && posArgc > fillCount) {
        if (explicitSelf.isNone() && totalExpected == 0) {
            for (int i = fillCount; i < posArgc; ++i) alignedArgs.push_back(argsBase[i]);
        }
    }
    
    ObjDict* kwargs = nullptr;
    if (!kwargsName.empty()) {
        kwargs = GcHeap::get().allocate<ObjDict>();
        GcObjGuard kwGuard(kwargs);
        alignedArgs[kwargSlot] = Value(kwargs);
    }
    
    for (int i = 0; i < kwArgc; ++i) {
        Value kwNameVal = argsBase[posArgc + i * 2];
        Value kwVal = argsBase[posArgc + i * 2 + 1];
        std::string kwName = kwNameVal.asString();
        
        bool found = false;
        for (int j = 0; j < totalExpected; ++j) {
            if (paramNames[j] == kwName) {
                if (j < dstIdx || !alignedArgs[j].isUninit()) {
                    JC2_THROW(TypeError, "Multiple values for argument '" + kwName + "'.");
                }
                alignedArgs[j] = kwVal;
                found = true;
                break;
            }
        }
        if (!found) {
            for (size_t j = 0; j < kwargNames.size(); ++j) {
                if (kwargNames[j] == kwName) {
                    int slot = kwStart + static_cast<int>(j);
                    if (!alignedArgs[slot].isUninit()) {
                        JC2_THROW(TypeError, "Multiple values for argument '" + kwName + "'.");
                    }
                    alignedArgs[slot] = kwVal;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            if (kwargs) {
                kwargs->set(Value(kwName), kwVal);
            } else {
                JC2_THROW(TypeError, "Unexpected keyword argument '" + kwName + "'.");
            }
        }
    }
    
    if (!restName.empty()) {
        ObjList* restList = GcHeap::get().allocate<ObjList>();
        if (!explicitSelf.isNone() && totalExpected == 0) {
            restList->vec.push_back(explicitSelf);
        }
        for (int i = fillCount; i < posArgc; ++i) {
            restList->vec.push_back(argsBase[i]);
        }
        alignedArgs[restSlot] = Value(restList);
    }
    
    // ★ 必填仅关键字检查（无默认值的仅关键字必须显式传）
    for (size_t i = 0; i < kwargNames.size(); ++i) {
        bool hasDefault = i < kwargHasDefault.size() && kwargHasDefault[i];
        if (!hasDefault && alignedArgs[kwStart + i].isUninit()) {
            JC2_THROW(RuntimeError, "Missing required keyword-only argument '" + kwargNames[i] + "'.");
        }
    }
    
    return alignedArgs;
}

Value VM::callTypeConverter(ObjTypeDef* td, int posArgc, int kwArgc, Value* argsBase) {
    std::vector<Value> args;
    // ★ 统一调用约定：有 rest/仅关键字/kwargs 的类型转换器，无论有无关键字一律走 alignArguments。
    bool hasRest = !td->converterRestName.empty() || !td->converterKwargNames.empty() || !td->converterKwargsName.empty();
    if (kwArgc > 0 || hasRest) {
        if (td->converterParamNames.empty() && td->converterRestName.empty() && td->converterKwargNames.empty() && td->converterKwargsName.empty()) {
            JC2_THROW(TypeError, "This type object does not support keyword arguments.");
        }
        std::vector<bool> kwargHasDefault(td->converterKwargNames.size(), false);
        int n = static_cast<int>(td->converterKwargNames.size());
        for (int i = 0; i < td->converterKwargDefaultCount && i < n; ++i) kwargHasDefault[n - 1 - i] = true;
        args = alignArguments(posArgc, kwArgc, argsBase, td->converterParamNames, td->converterRestName, td->converterKwargNames, td->converterKwargsName, Value::none(), kwargHasDefault);
    } else {
        args.reserve(posArgc);
        for (int i = 0; i < posArgc; ++i) args.push_back(argsBase[i]);
    }
    if (!td->converterArity.empty()) {
        int actual = 0;
        for (const auto& a : args) if (!a.isUninit()) actual++;
        if (td->converterArity.find(actual) == td->converterArity.end()) {
            std::string expected;
            for (auto aIt = td->converterArity.begin(); aIt != td->converterArity.end(); ++aIt) {
                if (aIt != td->converterArity.begin()) expected += " or ";
                expected += std::to_string(*aIt);
            }
            JC2_THROW(RuntimeError, "Function '" + td->name() + "' expects " + expected + " arguments, got " + std::to_string(actual) + ".");
        }
    }
    return td->converter(args);
}

void VM::execCall(int calleeReg, int argc, int kwArgc, int dstReg, bool isTailCall, Value explicitSelf, int resumeIp) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    // A tail call reuses the current register window. Close open upvalues before
    // argument setup overwrites that window; otherwise a by-reference capture
    // (ref x) would observe the callee's locals instead of the caller's x.
    if (isTailCall) closeUpvalues(currentFrame->registerBase);
    Value callee = registers[currentFrame->registerBase + calleeReg];
    
    if (callee.isString()) {
        const std::string& tag = callee.asString();
        auto it = globalNames.find(tag);
        if (it != globalNames.end()) {
            callee = globals[it->second];
        } else {
            auto nIt = nativeBuiltins.find(tag);
            if (nIt != nativeBuiltins.end()) {
                if (kwArgc > 0) {
                    callee = getBuiltinClosure(tag);
                } else {
                    auto ait = builtinArity.find(tag);
                    if (ait != builtinArity.end() && !ait->second.empty()) {
                        if (ait->second.find(argc) == ait->second.end()) {
                            std::string expected;
                            for (auto aIt = ait->second.begin(); aIt != ait->second.end(); ++aIt) {
                                if (aIt != ait->second.begin()) expected += " or ";
                                expected += std::to_string(*aIt);
                            }
                            JC2_THROW(RuntimeError, "Function '" + tag + 
                                "' expects " + expected + " arguments, got " + std::to_string(argc) + ".");
                        }
                    }
                    std::vector<Value> args;
                    args.reserve(argc);
                    for (int i = 0; i < argc; ++i) {
                        args.push_back(registers[currentFrame->registerBase + calleeReg + 1 + i]);
                    }
                auto nameFactoryIt = nameOperationFactories.find(tag);
                if (nameFactoryIt != nameOperationFactories.end()) {
                    auto op = nameFactoryIt->second(args);
                    if (op) {
                op->sink = isTailCall ? OperationSink::FrameReturn : OperationSink::Register;
                        op->sinkRegister = dstReg;
                        if (!isTailCall) op->resumeIp = resumeIp >= 0 ? resumeIp : currentFrame->ip;
                        currentFrame->operation = std::move(op);
                        return;
                    }
                }
                    pendingCallRefs.clear();
                    registers[currentFrame->registerBase + dstReg] = nIt->second(args);
                    return;
                }
            } else {
                JC2_THROW(RuntimeError, "Unknown function or not callable '" + tag + "'.");
            }
        }
    }

    if (callee.isType()) {
        ObjTypeDef* td = static_cast<ObjTypeDef*>(callee.asObj());
        if (td->converter) {
            pendingCallRefs.clear();
            registers[currentFrame->registerBase + dstReg] = 
                callTypeConverter(td, argc - 2 * kwArgc, kwArgc, &registers[currentFrame->registerBase + calleeReg + 1]);
            return;
        }
        if (td->types.size() == 1 && std::holds_alternative<BuiltinType>(td->types[0])) {
            BuiltinType bt = std::get<BuiltinType>(td->types[0]);
            if (bt == BuiltinType::TYPE_DEF) {
                if (kwArgc > 0) JC2_THROW(TypeError, "type() does not accept keyword arguments.");
                if (argc != 1) JC2_THROW(TypeError, "type() expects 1 argument.");
                Value v = registers[currentFrame->registerBase + calleeReg + 1];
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
                registers[currentFrame->registerBase + dstReg] = Value(internType(std::move(newTypes)));
                return;
            }
        }
        JC2_THROW(TypeError, "This type object is not callable.");
    }

    if (callee.isFunctionClosure()) {
        auto closure = callee.asFunction();
        if (closure->isBytecode()) {
            auto& fnDef = compiledFunctions[closure->compiledFnIndex];
            
            int posArgc = argc - 2 * kwArgc;
            

            // ★ 帧基址与参数基址解耦：被调帧放在调用方窗口之上，参数可以待在任意寄存器。
            int callerWindow = currentFrame->function
                ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
            int newBase = isTailCall ? currentFrame->registerBase
                                     : currentFrame->registerBase + callerWindow;
            int newTotalCount = fnDef->localCount + fnDef->refCount;
            PendingFrameGuard pfg(this, newBase, newTotalCount);

            int effectivePosArgc = posArgc;
            std::vector<Value> alignedArgs = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + calleeReg + 1], closure->paramNames, closure->restName, closure->kwargNames, closure->kwargsName, Value::none(), closure->kwargHasDefault, &effectivePosArgc);
            for (int i = 0; i < fnDef->arity; ++i) {
                if (alignedArgs[i].isUninit()) {
                    int expected = fnDef->arity;
                    if (expected < 0) expected = 0;
                    JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(expected) + " arguments.");
                }
            }
            if (fnDef->restName.empty() && static_cast<size_t>(effectivePosArgc) > static_cast<size_t>(fnDef->maxArity)) {
                int expected = fnDef->maxArity;
                if (expected < 0) expected = 0;
                JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects at most " + std::to_string(expected) + " arguments.");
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

            if (jitEntryPoints.count(closure->compiledFnIndex) && jitEntryPoints[closure->compiledFnIndex] != nullptr
                && !isTailCall && hasNativeStackHeadroom()) {
                CallFrame newFrame;
                newFrame.function = fnDef.get();
                newFrame.chunk = &fnDef->chunk;
                newFrame.ip = 0;
                newFrame.registerBase = newBase;
                newFrame.returnRegister = dstReg;
                newFrame.deferBase = static_cast<int>(deferStack.size());
                newFrame.closure = closure;
                newFrame.selfContext = explicitSelf;
                newFrame.classContext = (closure->owner_class ? Value(closure->owner_class) : Value::none());
                populateRefParams(newFrame, fnDef.get());
                
                if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
                profileFrameStart(&newFrame);
                frames[frameCount++] = newFrame;

                typedef uint64_t (*JitFunc)(Value*);
                JitFunc func = reinterpret_cast<JitFunc>(jitEntryPoints[closure->compiledFnIndex]);
                
                jit::g_jc2_jit_deoptimized = false;
                uint64_t retBits = func(&registers[newBase]);
                
                if (jit::g_jc2_jit_deoptimized) {
                    jit::g_jc2_jit_deoptimized = false;
                    // 去优化：状态已由 jc2_jit_deoptimize 恢复，直接继续解释执行
                    // ★ 从 deopt 中学习：把实际 site 标记为 megamorphic，
                    //   重编译时走 callout 通用路径，避免重复去优化。
                    if (newFrame.ip >= 0 && newFrame.ip < (int)fnDef->chunk.typeFeedback.size()) {
                        fnDef->chunk.typeFeedback[newFrame.ip] |= 0x80;
                    }
                    jitEntryPoints[closure->compiledFnIndex] = nullptr;
                    jitCompiledCode.erase(closure->compiledFnIndex);
                    fnDef->callCount = 0;
                    if (jit::g_jit_pending_exception) {
                        jit::g_jit_pending_exception = 0;
                        Value exVal = jit_exception_value;
                        jit_exception_value = Value::none();
                        throw ValueException(exVal);
                    }
                    int targetDepth = frameCount - 1;
                    try {
                        registers[currentFrame->registerBase + dstReg] = run(targetDepth);
                        return;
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
            
                Value retVal = Value::fromRawBits(retBits);
                registers[currentFrame->registerBase + dstReg] = retVal;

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
                return;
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
                currentFrame->closure = closure;
                currentFrame->selfContext = explicitSelf;
                currentFrame->classContext = (closure->owner_class ? Value(closure->owner_class) : Value::none());
                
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
            newFrame.returnRegister = dstReg;
            newFrame.deferBase = static_cast<int>(deferStack.size());
            newFrame.closure = closure;
            newFrame.selfContext = explicitSelf;
            newFrame.classContext = (closure->owner_class ? Value(closure->owner_class) : Value::none());
            
            populateRefParams(newFrame, fnDef.get());
            
            if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
            profileFrameStart(&newFrame);
            frames[frameCount++] = newFrame;
        } else if (closure->isNative()) {
            int posArgc = argc - 2 * kwArgc;
            std::vector<Value> args;
            
            // ★ 统一调用约定：只要 builtin 声明了 rest/仅关键字/kwargs，无论有无关键字
            //   一律走 alignArguments，rest 收集成 list、仅关键字槽位用 uninit 占位，
            //   fn 收到的 args 结构由签名元数据唯一决定。纯固定参数 builtin 才走直接 push。
            bool hasRest = !closure->restName.empty() || !closure->kwargNames.empty() || !closure->kwargsName.empty();
            if (kwArgc > 0 || hasRest) {
                if (closure->paramNames.empty() && closure->restName.empty() && closure->kwargNames.empty() && closure->kwargsName.empty()) {
                    JC2_THROW(TypeError, "Native function '" + closure->rawBody + "' does not support keyword arguments.");
                }
                args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + calleeReg + 1], closure->paramNames, closure->restName, closure->kwargNames, closure->kwargsName, Value::none(), closure->kwargHasDefault);
                
                int expected = closure->minArgs();
                for (int i = 0; i < expected; ++i) {
                    if (args[i].isUninit()) {
                        JC2_THROW(RuntimeError, "Function '" + closure->rawBody + "' requires at least " + std::to_string(closure->minArgs()) + " arguments.");
                    }
                }
            } else {
                for (int i = 0; i < argc; ++i) {
                    args.push_back(registers[currentFrame->registerBase + calleeReg + 1 + i]);
                }
            }

            int totalArgc = static_cast<int>(args.size());
            auto ait = builtinArity.find(closure->rawBody);
            if (ait != builtinArity.end() && !ait->second.empty()) {
                // For builtins with specific arities, we need to count non-uninit args if kwArgc > 0
                int actualArgc = totalArgc;
                if (kwArgc > 0) {
                    actualArgc = 0;
                    for (const auto& arg : args) {
                        if (!arg.isUninit()) actualArgc++;
                    }
                }
                if (ait->second.find(actualArgc) == ait->second.end()) {
                    std::string expected;
                    for (auto aIt = ait->second.begin(); aIt != ait->second.end(); ++aIt) {
                        if (aIt != ait->second.begin()) expected += " or ";
                        expected += std::to_string(*aIt);
                    }
                    JC2_THROW(RuntimeError, "Function '" + closure->rawBody + 
                        "' expects " + expected + " arguments, got " + std::to_string(actualArgc) + ".");
                }
            } else if (closure->restName.empty()) {
                int expectedMin = closure->minArgs();
                int expectedMax = closure->maxArgs();
                if (totalArgc < expectedMin || totalArgc > expectedMax) {
                    JC2_THROW(RuntimeError, "Function '" + closure->rawBody + 
                        "' expects " + std::to_string(closure->minArgs()) + " to " + 
                        std::to_string(closure->maxArgs()) + " arguments, got " + 
                        std::to_string(totalArgc) + ".");
                }
            }

            // 注意：普通全局 native 的 args 不补位 —— reg() 的多 arity native（ones/zeros/
            // randmat/seq…）用 args.size() 区分重载，补位会改变判定。只有原型方法
            // （regMethod）声明了固定可选形参，在方法调用路径里补（见 padOptionalArgs）。
            auto closureFactoryIt = nativeOperationFactories.find(closure);
            if (closureFactoryIt != nativeOperationFactories.end()) {
                auto op = closureFactoryIt->second(explicitSelf, args);
                if (op) {
                op->sink = isTailCall ? OperationSink::FrameReturn : OperationSink::Register;
                    op->sinkRegister = dstReg;
                    if (!isTailCall) op->resumeIp = resumeIp >= 0 ? resumeIp : currentFrame->ip;
                    currentFrame->operation = std::move(op);
                    return;
                }
            }
            helpers::nativeSelfStack.push_back(explicitSelf);
            helpers::nativeClassStack.push_back(closure->owner_class ? Value(closure->owner_class) : Value::none());
            pendingCallRefs.clear();
            try {
                auto& fn = std::any_cast<NativeCallable&>(closure->nativeFn);
                registers[currentFrame->registerBase + dstReg] = fn(args);
            } catch (...) {
                helpers::nativeSelfStack.pop_back();
                helpers::nativeClassStack.pop_back();
                throw;
            }
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
        }
    } else if (callee.isClass()) {
        auto cls = static_cast<ObjClass*>(callee.asObj());
        if (cls->isTrait) JC2_THROW(TypeError, "'" + cls->name + "' is a trait and cannot be instantiated.");

        // ★ 先快照实参：下面为了 GC 安全会立刻把新实例写进 dstReg，而 CALL 的零搬运快路径
        //   会让参数留在低寄存器——dst 完全可能与某个参数槽重合，晚读就会读到实例本身。
        std::vector<Value> classArgs;
        classArgs.reserve(argc);
        for (int i = 0; i < argc; ++i) {
            classArgs.push_back(registers[currentFrame->registerBase + calleeReg + 1 + i]);
        }

        if (cls->native_allocator) {
            if (kwArgc > 0) JC2_THROW(TypeError, "Native class allocator does not support keyword arguments.");
            pendingCallRefs.clear();
            registers[currentFrame->registerBase + dstReg] = cls->native_allocator(classArgs);
            return;
        }

        auto instance = GcHeap::get().allocate<ObjInstance>();
        registers[currentFrame->registerBase + dstReg] = Value(instance); // ★ 立即 Root 防止 GC 误杀
        instance->classDef = cls;
        snapshotMembers(cls, Value(instance));   // ★ 构造快照（§2.4）

        // ★ 字段默认值初始化：用独立调用执行（callVMFunction 走标准帧基址，不会踩到本次构造
        // 参数所在的 calleeReg+1 起那段寄存器）。先于用户 init 执行，保证 init 内能读到字段
        // 默认值。这是为修复「trait/父类的字段初始化器都叫 <init>、按名复制时互相覆盖」导致的
        // 字段默认值丢失（详见 IRBuilder 中 JC2_FIELD_INIT_NAME 的合成处）。
        runFieldInitializers(cls, Value(instance));
        
        ObjClosure* initMethod = findInitMethod(cls);
        // ★ 没有 init：构造到此即结束，立刻做存在性检查（构造时抛）
        if (!initMethod) checkRequiredMembersInitialized(cls, Value(instance));
        
        if (initMethod) {
            if (initMethod->isBytecode()) {
                auto& fnDef = compiledFunctions[initMethod->compiledFnIndex];
                
                int posArgc = argc - 2 * kwArgc;
                // ★ 帧基址与参数基址解耦：非尾调用把被调帧放在调用方窗口之上。
                //   尾调用则替换当前帧（下面的 isTailCall 分支），帧基址仍是 registerBase，
                //   所以参数必须落在 registerBase..；实例通过 selfContext 带回，不会被覆盖。
                int callerWindow = currentFrame->function
                    ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
                int newBase = isTailCall ? currentFrame->registerBase
                                         : currentFrame->registerBase + callerWindow;
                int newTotalCount = fnDef->localCount + fnDef->refCount;
                PendingFrameGuard pfg(this, newBase, newTotalCount);

                int effectivePosArgc = posArgc;
                std::vector<Value> alignedArgs = alignArguments(posArgc, kwArgc, classArgs.data(), initMethod->paramNames, initMethod->restName, initMethod->kwargNames, initMethod->kwargsName, Value::none(), initMethod->kwargHasDefault, &effectivePosArgc);
                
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
                    currentFrame->closure = initMethod;
                    currentFrame->selfContext = Value(instance);
                    currentFrame->classContext = Value(cls);
                    currentFrame->checkRequiredOnReturn = true;
                    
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
                newFrame.returnRegister = dstReg;
                newFrame.deferBase = static_cast<int>(deferStack.size());
                newFrame.closure = initMethod;
                newFrame.selfContext = Value(instance);
                newFrame.classContext = Value(cls);
                newFrame.checkRequiredOnReturn = true;
                
                populateRefParams(newFrame, fnDef.get());
                
                if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
                profileFrameStart(&newFrame);
                frames[frameCount++] = newFrame;
            } else if (initMethod->isNative()) {
                int posArgc = argc - 2 * kwArgc;
                std::vector<Value> args;
                
                if (kwArgc > 0) {
                    if (initMethod->paramNames.empty()) {
                        JC2_THROW(TypeError, "Native method 'init' does not support keyword arguments.");
                    }
                    args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + calleeReg + 1], initMethod->paramNames, initMethod->restName, initMethod->kwargNames, initMethod->kwargsName, Value::none(), initMethod->kwargHasDefault);
                    
                    for (int i = 0; i < static_cast<int>(initMethod->minArgs()); ++i) {
                        if (args[i].isUninit()) {
                            JC2_THROW(RuntimeError, "Method 'init' requires at least " + std::to_string(initMethod->minArgs()) + " arguments.");
                        }
                    }
                } else {
                    args.reserve(argc);
                    for (int i = 0; i < argc; ++i) args.push_back(registers[currentFrame->registerBase + calleeReg + 1 + i]);
                }

                int totalArgc = static_cast<int>(args.size());
                if (initMethod->restName.empty()) {
                    if (totalArgc < static_cast<int>(initMethod->minArgs()) || totalArgc > static_cast<int>(initMethod->maxArgs())) {
                        JC2_THROW(RuntimeError, "Method 'init' expects " + std::to_string(initMethod->minArgs()) + " to " + 
                            std::to_string(initMethod->maxArgs()) + " arguments, got " + 
                            std::to_string(totalArgc) + ".");
                    }
                }
                initMethod->padOptionalArgs(args);

                helpers::nativeSelfStack.push_back(Value(instance));
                helpers::nativeClassStack.push_back(Value(cls));
                pendingCallRefs.clear();
                try {
                    auto& fn = std::any_cast<NativeCallable&>(initMethod->nativeFn);
                    fn(args);
                } catch (...) {
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                    throw;
                }
                helpers::nativeSelfStack.pop_back();
                helpers::nativeClassStack.pop_back();
                registers[currentFrame->registerBase + dstReg] = Value(instance);
            }
        } else {
            if (cls->is_native) {
                pendingCallRefs.clear();
                JC2_THROW(TypeError, "Cannot instantiate native class '" + cls->name + "' directly.");
            }
            if (argc > 0) {
                pendingCallRefs.clear();
                JC2_THROW(TypeError, "Class takes no arguments directly.");
            }
            registers[currentFrame->registerBase + dstReg] = Value(instance);
            pendingCallRefs.clear();
        }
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
                auto& fnDef = compiledFunctions[method->compiledFnIndex];
                
                int posArgc = argc - 2 * kwArgc;
                // ★ 帧基址与参数基址解耦：非尾调用把被调帧放在调用方窗口之上。
                //   尾调用则替换当前帧（下面的 isTailCall 分支），帧基址仍是 registerBase，
                //   所以参数必须落在 registerBase..；实例通过 selfContext 带回，不会被覆盖。
                int callerWindow = currentFrame->function
                    ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
                int newBase = isTailCall ? currentFrame->registerBase
                                         : currentFrame->registerBase + callerWindow;
                int newTotalCount = fnDef->localCount + fnDef->refCount;
                PendingFrameGuard pfg(this, newBase, newTotalCount);

                int effectivePosArgc = posArgc;
                std::vector<Value> alignedArgs = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + calleeReg + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault, &effectivePosArgc);
                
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
                    currentFrame->selfContext = callee;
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
                newFrame.returnRegister = dstReg;
                newFrame.deferBase = static_cast<int>(deferStack.size());
                newFrame.closure = method;
                newFrame.selfContext = callee;
                newFrame.classContext = Value(owningClass);
                
                populateRefParams(newFrame, fnDef.get());
                
                if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
                profileFrameStart(&newFrame);
                frames[frameCount++] = newFrame;
            } else if (method->isNative()) {
                int posArgc = argc - 2 * kwArgc;
                std::vector<Value> args;
                
                // ★ 统一调用约定（同 execCall 的 nativeFn 路径）
                bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
                if (kwArgc > 0 || hasRest) {
                    if (method->paramNames.empty() && method->restName.empty() && method->kwargNames.empty() && method->kwargsName.empty()) {
                        JC2_THROW(TypeError, "Native method '__call__' does not support keyword arguments.");
                    }
                    args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + calleeReg + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
                    
                    for (int i = 0; i < static_cast<int>(method->minArgs()); ++i) {
                        if (args[i].isUninit()) {
                            JC2_THROW(RuntimeError, "Method '__call__' requires at least " + std::to_string(method->minArgs()) + " arguments.");
                        }
                    }
                } else {
                    args.reserve(argc);
                    for (int i = 0; i < argc; ++i) {
                        args.push_back(registers[currentFrame->registerBase + calleeReg + 1 + i]);
                    }
                }

                method->padOptionalArgs(args);

                helpers::nativeSelfStack.push_back(callee);
                helpers::nativeClassStack.push_back(Value(owningClass));
                pendingCallRefs.clear();
                try {
                    auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
                    registers[currentFrame->registerBase + dstReg] = fn(args);
                } catch (...) {
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                    throw;
                }
                helpers::nativeSelfStack.pop_back();
                helpers::nativeClassStack.pop_back();
            }
        } else {
            errTargetNotCallable();
        }
    } else {
        errTargetNotCallable();
    }
}


}  // namespace jc

