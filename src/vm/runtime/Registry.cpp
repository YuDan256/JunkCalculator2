#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "memory/GcHeap.h"

namespace jc {

#include "vm/BytecodeSerializer.h"

Value VM::makeTokenInstance(const Token& t) {
    Value tokenClassVal = getBuiltinValue("Token");
    if (!tokenClassVal.isClass()) return Value::none();

    ObjInstance* inst = GcHeap::get().allocate<ObjInstance>();
    inst->classDef = static_cast<ObjClass*>(tokenClassVal.asObj());
    std::string typeStr = tokenTypeToString(t.type);
    size_t paren = typeStr.find('(');
    if (paren != std::string::npos) {
        typeStr = typeStr.substr(0, paren);
    }

    inst->ownPut("type", Value(typeStr), false, false);
    inst->ownPut("lexeme", Value(t.lexeme), false, false);
    inst->ownPut("line", Value::fromInt32(t.line), false, false);
    inst->ownPut("position", Value::fromInt32(t.position), false, false);

    return Value(inst);
}

void VM::registerBuiltin(const std::string& name, NativeCallable fn, std::vector<std::string> paramNames, std::string restName, std::vector<std::string> kwargNames, std::string kwargsName, int kwargDefaultCount, std::vector<std::string> kwargDefaultValueTexts, std::vector<TypeSig> paramTypes, TypeSig returnType, int defaultCount) {
    nativeBuiltins[name] = fn;
    builtinParamNames[name] = paramNames;
    builtinRestName[name] = std::move(restName);
    builtinKwargNames[name] = std::move(kwargNames);
    builtinKwargsName[name] = std::move(kwargsName);
    builtinKwargDefaultCount[name] = kwargDefaultCount;
    builtinKwargDefaultValueTexts[name] = std::move(kwargDefaultValueTexts);
    builtinParamTypes[name] = std::move(paramTypes);
    builtinReturnType[name] = std::move(returnType);
    builtinDefaultCount[name] = defaultCount;
    if (name == "len") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) {
            return makeProtocolOperation(ProtocolKind::Len, args, " ", "\n");
        };
    }
    if (name == "str") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            PrintOptions options;
            return makeRenderOperation({args[0]}, options, false, " ", "\n");
        };
    }
    if (name == "print") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            std::vector<Value> items;
            std::string sep = " ";
            std::string end = "\n";
            if (!args.empty() && args[0].isObjType(ObjType::LIST)) {
                items = static_cast<ObjList*>(args[0].asObj())->vec;
            } else {
                items = args;
            }
            if (args.size() > 1 && !args[1].isUninit()) sep = args[1].asString();
            if (args.size() > 2 && !args[2].isUninit()) end = args[2].asString();
            PrintOptions options;
            return makeRenderOperation(std::move(items), options, true, sep, end);
        };
    }
    if (name == "abs") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            return makeDunderOperation(args[0], "__abs__", {});
        };
    }
    if (name == "format") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.empty() || !args[0].isString()) return nullptr;
            std::vector<Value> items(args.begin() + 1, args.end());
            return makeFormatOperation(args[0].asString(), std::move(items));
        };
    }
    if (name == "toList") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            return makeIterCollectOperation(args[0], false);
        };
    }
    if (name == "toSet") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            return makeIterCollectOperation(args[0], true);
        };
    }
    if (name == "toArray") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            return makeToArrayOperation(args[0]);
        };
    }
    if (name == "hash") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            return makeDunderOperation(args[0], "__hash__", {}, 1);
        };
    }
    if (name == "repr") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.empty()) return nullptr;
            auto readLimit = [](const Value& v, int fallback, const char* name) -> int {
                if (v.isUninit()) return fallback;
                if (!v.isInt32() && !v.isFloat()) {
                    JC2_THROW(TypeError, std::string("repr() ") + name + " must be an integer.");
                }
                int n = static_cast<int>(v.asFloat());
                if (n < 0) JC2_THROW(ValueError, std::string("repr() ") + name + " must be >= 0.");
                return n;
            };
            PrintOptions options;
            options.quoteStrings = true;
            options.useRepr = true;
            if (args.size() > 1) options.elems = readLimit(args[1], options.elems, "elems");
            if (args.size() > 2) options.rows = readLimit(args[2], options.rows, "rows");
            if (args.size() > 3) options.cols = readLimit(args[3], options.cols, "cols");
            if (args.size() > 4) options.nodes = readLimit(args[4], options.nodes, "nodes");
            return makeRenderOperation({args[0]}, options, false, " ", "\n");
        };
    }
    if (name == "assert") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.empty()) return nullptr;
            return makeTruthinessOperation(3, args);
        };
    }
    if (name == "not") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 1) return nullptr;
            return makeTruthinessOperation(0, args);
        };
    }
    if (name == "and") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 2) return nullptr;
            return makeTruthinessOperation(1, args);
        };
    }
    if (name == "or") {
        nameOperationFactories[name] = [this](const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
            if (args.size() != 2) return nullptr;
            return makeTruthinessOperation(2, args);
        };
    }
    }

Value VM::getBuiltinClosure(const std::string& name) {
    auto it = builtinClosures.find(name);
    if (it != builtinClosures.end()) {
        return it->second;
    }
    auto nit = nativeBuiltins.find(name);
    if (nit != nativeBuiltins.end()) {
        auto closure = GcHeap::get().allocate<ObjClosure>(
            std::vector<std::string>{},
            std::vector<bool>{},
            name,
            nullptr
        );
        closure->nativeFn = std::make_any<NativeCallable>(nit->second);
        auto pit = builtinParamNames.find(name);
        auto rit = builtinRestName.find(name);
        auto kwit = builtinKwargNames.find(name);
        auto kwnit = builtinKwargsName.find(name);
        auto kwdcit = builtinKwargDefaultCount.find(name);
        auto kwdtit = builtinKwargDefaultValueTexts.find(name);
        int defaultCount = builtinDefaultCount[name];
        if (pit != builtinParamNames.end()) {
            closure->paramNames = pit->second;
            for (size_t j = 0; j < closure->paramNames.size(); ++j) {
                closure->isRef.push_back(false);
            }
        }
        if (rit != builtinRestName.end()) closure->restName = rit->second;
        if (kwit != builtinKwargNames.end()) closure->kwargNames = kwit->second;
        if (kwnit != builtinKwargsName.end()) closure->kwargsName = kwnit->second;
        if (kwdcit != builtinKwargDefaultCount.end()) closure->setKwargDefaultsFromCount(kwdcit->second);
        if (kwdtit != builtinKwargDefaultValueTexts.end()) closure->kwargDefaultValueTexts = kwdtit->second;
        for (int j = 0; j < defaultCount; ++j) {
            closure->defaultValues.push_back(Value::uninit());
        }
        closure->padOptionals = defaultCount > 0;
        auto nameFactoryIt = nameOperationFactories.find(name);
        if (nameFactoryIt != nameOperationFactories.end()) {
            if (name == "print") {
                nativeOperationFactories[closure] = [this](const Value&, const std::vector<Value>& args) {
                    std::vector<Value> items;
                    if (!args.empty() && args[0].isObjType(ObjType::LIST)) {
                        items = static_cast<ObjList*>(args[0].asObj())->vec;
                    }
                    std::string sep = (args.size() > 1 && !args[1].isUninit()) ? args[1].asString() : " ";
                    std::string end = (args.size() > 2 && !args[2].isUninit()) ? args[2].asString() : "\n";
                    return makeProtocolOperation(ProtocolKind::Print, std::move(items), sep, end);
                };
            } else if (name == "format") {
                nativeOperationFactories[closure] = [this](const Value&, const std::vector<Value>& args) {
                    std::string fmt;
                    std::vector<Value> items;
                    if (!args.empty() && args[0].isString()) fmt = args[0].asString();
                    if (args.size() > 1 && args[1].isObjType(ObjType::LIST)) {
                        items = static_cast<ObjList*>(args[1].asObj())->vec;
                    }
                    return makeFormatOperation(fmt, std::move(items));
                };
            } else {
                auto nameFactory = nameFactoryIt->second;
                nativeOperationFactories[closure] = [nameFactory](const Value&, const std::vector<Value>& args) {
                    return nameFactory(args);
                };
            }
        }
        Value val(closure);
        builtinClosures[name] = val;
        return val;
    }
    return Value::none();
}

Value VM::getGlobalChecked(const std::string& name) {
    auto it = globalNames.find(name);
    if (it != globalNames.end()) return globals[it->second];
    Value builtinVal = getBuiltinValue(name);
    if (builtinVal.isNone()) builtinVal = getBuiltinClosure(name);
    if (!builtinVal.isNone()) return builtinVal;
    JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
}


}  // namespace jc
