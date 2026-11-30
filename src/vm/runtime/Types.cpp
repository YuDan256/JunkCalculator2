#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "memory/GcHeap.h"

namespace jc {

std::string VM::getTypeName(const Value& val) {
    if (val.isUninit()) return "Uninitialized";
    return val.typeName();
}


bool VM::checkValueType(const Value& val, ObjTypeDef* td) {
    for (const auto& t : td->types) {
        if (std::holds_alternative<BuiltinType>(t)) {
            BuiltinType bt = std::get<BuiltinType>(t);
            switch (bt) {
                case BuiltinType::ANY: return true;
                case BuiltinType::INT: if (val.isInt32() || val.isObjType(ObjType::BIGINT)) return true; break;
                case BuiltinType::FLOAT: if (val.isFloat()) return true; break;
                case BuiltinType::STRING: if (val.isString()) return true; break;
                case BuiltinType::BOOL: if (val.isBool()) return true; break;
                case BuiltinType::NONE_TYPE: if (val.isNone()) return true; break;
                case BuiltinType::LIST: if (val.isObjType(ObjType::LIST)) return true; break;
                case BuiltinType::DICT: if (val.isObjType(ObjType::DICT)) return true; break;
                case BuiltinType::SET: if (val.isObjType(ObjType::SET)) return true; break;
                case BuiltinType::FRACTION: if (val.isObjType(ObjType::FRACTION)) return true; break;
                case BuiltinType::COMPLEX: if (val.isObjType(ObjType::COMPLEX)) return true; break;
                case BuiltinType::SYMBOLIC: if (val.isObjType(ObjType::SYMBOLIC)) return true; break;
                case BuiltinType::REALMAT: if (val.isObjType(ObjType::REAL_MATRIX)) return true; break;
                case BuiltinType::COMPLEXMAT: if (val.isObjType(ObjType::COMPLEX_MATRIX)) return true; break;
                case BuiltinType::SYMMAT: if (val.isObjType(ObjType::SYM_MATRIX)) return true; break;
                case BuiltinType::FUNC: if (val.isFunctionClosure()) return true; break;
                case BuiltinType::CLASS: if (val.isClass()) return true; break;
                case BuiltinType::INSTANCE: if (val.isInstance()) return true; break;
                case BuiltinType::NAMESPACE: if (val.isObjType(ObjType::NAMESPACE)) return true; break;
                case BuiltinType::TYPE_DEF: if (val.isType()) return true; break;
                case BuiltinType::SLICE: if (val.isObjType(ObjType::SLICE)) return true; break;
                case BuiltinType::CUSTOM_CLASS: break;
            }
        } else {
            ObjClass* expectedClass = std::get<ObjClass*>(t);
            if (val.isInstance() && val.asInstance()->classDef->conformsTo(expectedClass)) return true;
        }
    }
    return false;
}

void VM::assertTypeMatches(const Value& val, const Value& typeObj, AssertContext ctx, const std::string& name) {
    std::string subject;
    bool isReturn = false;
    if (ctx == AssertContext::Param) subject = "Parameter '" + name + "'";
    else if (ctx == AssertContext::Return) { subject = "Function '" + name + "'"; isReturn = true; }
    else subject = name.empty() ? std::string("Expression") : "Variable '" + name + "'";

    if (typeObj.isClass()) {
        ObjClass* expectedClass = static_cast<ObjClass*>(typeObj.asObj());
        bool matched = val.isInstance() && val.asInstance()->classDef->conformsTo(expectedClass);
        if (!matched) {
            if (isReturn) JC2_THROW(TypeError, "Function '" + name + "' expected to return '" + expectedClass->name + "', but returned '" + getTypeName(val) + "'.");
            JC2_THROW(TypeError, "" + subject + " expected type '" + expectedClass->name + "', got '" + getTypeName(val) + "'.");
        }
        return;
    }

    if (!typeObj.isType()) JC2_THROW(TypeError, "Expected a type object for type assertion.");

    if (!checkValueType(val, static_cast<ObjTypeDef*>(typeObj.asObj()))) {
        if (isReturn) JC2_THROW(TypeError, "Function '" + name + "' expected to return '" + static_cast<ObjTypeDef*>(typeObj.asObj())->name() + "', but returned '" + getTypeName(val) + "'.");
        JC2_THROW(TypeError, "" + subject + " expected type '" + static_cast<ObjTypeDef*>(typeObj.asObj())->name() + "', got '" + getTypeName(val) + "'.");
    }
}

void VM::execAssertParamType(const Value& val, int paramIdx, uint32_t nameIdx) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    if (!currentFrame->closure || !currentFrame->closure->paramTypes) return;
    
    if (paramIdx >= currentFrame->closure->paramTypesCount) return;
    Value typeObj = currentFrame->closure->paramTypes[paramIdx];
    if (typeObj.isNone()) return;
    const std::string& paramName = currentFrame->function->chunk.constants.data()[nameIdx].asString();
    assertTypeMatches(val, typeObj, AssertContext::Param, paramName);
}

void VM::execAssertReturnType(const Value& val) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    if (!currentFrame->closure || currentFrame->closure->returnType.isNone()) return;
    assertTypeMatches(val, currentFrame->closure->returnType, AssertContext::Return, currentFrame->function->name);
}

void VM::execAssertType(const Value& val, const Value& typeObj, uint32_t nameIdx) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    const std::string& name = currentFrame->function->chunk.constants.data()[nameIdx].asString();
    assertTypeMatches(val, typeObj, AssertContext::Variable, name);
}

}  // namespace jc

