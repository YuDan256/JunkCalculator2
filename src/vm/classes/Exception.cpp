#include "vm/VM.h"
#include "memory/GcHeap.h"
#include "memory/Exceptions.h"
#include "frontend/Highlight.h"
#include "frontend/Lexer.h"
#include "frontend/Parser.h"
#include "frontend/ASTConverter.h"
#include <cmath>
#include <sstream>

namespace jc {

void registerExceptionClass() {
    if (!VM::activeVM) return;

    // --- Exception Class ---
    ObjClass* exceptionClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard excGuard(exceptionClass);
    exceptionClass->name = "Exception";
    exceptionClass->is_native = true;

    auto excInit = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"type", "message"}, std::vector<bool>{false, false}, "<init>", nullptr);
    excInit->defaultValues.push_back(Value::none());
    excInit->defaultValues.push_back(Value(""));  // ★ message 默认空字符串
    GcObjGuard excInitGuard(excInit);
    excInit->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        
        if (args.size() == 0) {
            // ★ 默认构造：type = 类名，message = ""
            inst->properties["type"] = {Value(inst->classDef->name), false, false};
            inst->properties["message"] = {Value(""), false, false};
        } else if (args.size() == 1) {
            inst->properties["type"] = {Value(inst->classDef->name), false, false};
            inst->properties["message"] = {args[0], false, false};
        } else {
            inst->properties["type"] = {args[0], false, false};
            inst->properties["message"] = {args[1], false, false};
        }
        inst->properties["traceback"] = {Value(""), false, false};
        inst->properties["suppressed"] = {Value(GcHeap::get().allocate<ObjList>()), false, false};
        
        return self;
    });
    exceptionClass->initFn = {Value(excInit), false, false};

    auto excRepl = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__repr__", nullptr);
    GcObjGuard excReplGuard(excRepl);
    excRepl->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        std::string typeStr = "Exception";
        std::string msg = "Unknown Error";
        
        auto itType = inst->properties.find("type");
        if (itType != inst->properties.end()) {
            Value tVal = itType->second.val;
            typeStr = tVal.isString() ? tVal.asString() : tVal.toRepr();
        }
        
        auto itMsg = inst->properties.find("message");
        if (itMsg != inst->properties.end()) {
            Value mVal = itMsg->second.val;
            msg = mVal.isString() ? mVal.asString() : mVal.toRepr();
        }
        
        if (typeStr == "Exception") {
            return Value("<Exception: " + msg + ">");
        } else {
            return Value("<Exception " + typeStr + ": " + msg + ">");
        }
    });
    exceptionClass->properties["__repr__"] = {Value(excRepl), false, false};

    auto excStr = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__str__", nullptr);
    GcObjGuard excStrGuard(excStr);
    excStr->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        std::string typeStr = "Exception";
        std::string msg = "Unknown Error";
        std::string tb = "";
        ObjList* supp = nullptr;
        
        auto itType = inst->properties.find("type");
        if (itType != inst->properties.end()) {
            Value tVal = itType->second.val;
            typeStr = tVal.isString() ? tVal.asString() : tVal.toRepr();
        }
        
        auto itMsg = inst->properties.find("message");
        if (itMsg != inst->properties.end()) {
            Value mVal = itMsg->second.val;
            msg = mVal.isString() ? mVal.asString() : mVal.toRepr();
        }
        
        auto itTb = inst->properties.find("traceback");
        if (itTb != inst->properties.end()) {
            Value tbVal = itTb->second.val;
            tb = tbVal.isString() ? tbVal.asString() : tbVal.toRepr();
        }
        
        auto itSupp = inst->properties.find("suppressed");
        if (itSupp != inst->properties.end()) {
            Value sVal = itSupp->second.val;
            if (sVal.isObjType(ObjType::LIST)) supp = static_cast<ObjList*>(sVal.asObj());
        }
        
        std::ostringstream oss;
        if (msg.find("Error:") != std::string::npos || msg.find("Exception:") != std::string::npos) {
            oss << msg;
        } else {
            oss << typeStr << ": " << msg;
        }
        if (!tb.empty()) {
            oss << tb;
        }
        if (supp && !supp->vec.empty()) {
            oss << "\n\n" << jc::col(jc::Ansi::BRIGHT_RED) << "Suppressed Exceptions (from defer):" << jc::col(jc::Ansi::RESET);
            for (const auto& s : supp->vec) {
                oss << "\n----------------------------------------\n";
                if (s.isInstance() && s.asInstance()->classDef->name == "Exception") {
                    auto [dunderStr, owner] = VM::activeVM->findDunder(s, "__str__");
                    if (dunderStr) {
                        try {
                            oss << VM::activeVM->callDunder(s, dunderStr, owner, {}).asString();
                        } catch (...) {
                            oss << s.toRepr();
                        }
                    } else {
                        oss << s.toRepr();
                    }
                } else {
                    oss << s.toRepr();
                }
            }
        }
        return Value(oss.str());
    });
    exceptionClass->properties["__str__"] = {Value(excStr), false, false};

    VM::activeVM->registerBuiltinValue("Exception", Value(exceptionClass));
    VM::activeVM->exceptionClass = exceptionClass;
}

void registerBuiltinExceptionClasses() {
    if (!VM::activeVM) return;
    ObjClass* exceptionClass = VM::activeVM->exceptionClass;

    // --- 内置异常类（extends Exception，永生代）---
    // 在 registerAll 的 isInitializing=true 期间 allocate，自动永生代；
    // 同时把类指针写回 err::XxxClass，供 JC2_THROW 编译期绑定。
    {
        struct ExceptionClassEntry { const char* name; ObjClass** slot; };
        const ExceptionClassEntry exceptionClasses[] = {
            {"TypeError",     &err::TypeErrorClass},
            {"ValueError",    &err::ValueErrorClass},
            {"MathError",     &err::MathErrorClass},
            {"MatchError",    &err::MatchErrorClass},
            {"IOError",       &err::IOErrorClass},
            {"RuntimeError",  &err::RuntimeErrorClass},
            {"OverflowError", &err::OverflowErrorClass},
            {"CalculusError", &err::CalculusErrorClass},
            {"SymbolicError", &err::SymbolicErrorClass},
            // ★ 迭代结束信号：`__next__` 抛它表示"到头了"，不当作错误打印
            {"StopIteration", &err::StopIterationClass},
        };
        for (const auto& entry : exceptionClasses) {
            ObjClass* cls = GcHeap::get().allocate<ObjClass>();
            GcObjGuard clsGuard(cls);
            cls->name = entry.name;
            cls->parent = exceptionClass;
            VM::activeVM->registerBuiltinValue(entry.name, Value(cls));
            *entry.slot = cls;
        }
    }
}

}  // namespace jc

