#include "PredefinedClasses.h"
#include "VM.h"
#include "../memory/GcHeap.h"
#include "../frontend/Highlight.h"
#include "../frontend/Lexer.h"
#include "../frontend/Parser.h"
#include "../frontend/ASTConverter.h"
#include <cmath>
#include <sstream>

namespace jc {

struct RangeData {
    double start;
    double end;
    double step;
    bool isInt;
    int64_t length;
};

struct RangeIterData {
    Value rangeObj;
    int64_t currentIndex;
};

void registerPredefinedClasses() {
    if (!VM::activeVM) return;

    // --- Range Class ---
    ObjClass* rangeClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard rcGuard(rangeClass);
    rangeClass->name = "Range";
    rangeClass->is_native = true;

    // __init__(*args)
    auto rangeInit = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "<init>", nullptr, "args");
    GcObjGuard riGuard(rangeInit);
    rangeInit->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        
        double start = 0, end = 0, step = 1;
        if (args.size() == 1) {
            end = args[0].asFloat();
        } else if (args.size() == 2) {
            start = args[0].asFloat();
            end = args[1].asFloat();
        } else if (args.size() == 3) {
            start = args[0].asFloat();
            end = args[1].asFloat();
            step = args[2].asFloat();
        } else {
            JC2_THROW(TypeError, "range expected 1 to 3 arguments.");
        }

        if (step == 0.0) JC2_THROW(ValueError, "range() arg 3 must not be zero.");

        bool isInt = (std::floor(start) == start) && (std::floor(step) == step) && (std::floor(end) == end);
        
        int64_t len = 0;
        if (step > 0 && end > start) {
            len = static_cast<int64_t>(std::ceil((end - start) / step));
        } else if (step < 0 && end < start) {
            len = static_cast<int64_t>(std::ceil((start - end) / (-step)));
        }

        RangeData data{start, end, step, isInt, len};
        inst->nativeData = std::make_any<RangeData>(data);
        
        return self;
    });
    rangeClass->initFn = {Value(rangeInit), false, false};

    // __len__()
    auto rangeLen = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__len__", nullptr);
    GcObjGuard rlGuard(rangeLen);
    rangeLen->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto& data = std::any_cast<RangeData&>(self.asInstance()->nativeData);
        return Value(BigInt(data.length));
    });
    rangeClass->properties["__len__"] = {Value(rangeLen), false, false};

    // __bool__()：空 range 为假，与空矩阵/空容器同口径
    auto rangeBool = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__bool__", nullptr);
    GcObjGuard rbGuard(rangeBool);
    rangeBool->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto& data = std::any_cast<RangeData&>(self.asInstance()->nativeData);
        return Value(data.length > 0);
    });
    rangeClass->properties["__bool__"] = {Value(rangeBool), false, false};

    // __str__()
    auto rangeStr = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__str__", nullptr);
    GcObjGuard rsGuard(rangeStr);
    rangeStr->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto& data = std::any_cast<RangeData&>(self.asInstance()->nativeData);
        std::ostringstream oss;
        oss << "range(" << data.start << ", " << data.end << ", " << data.step << ")";
        return Value(oss.str());
    });
    rangeClass->properties["__str__"] = {Value(rangeStr), false, false};
    rangeClass->properties["__repr__"] = {Value(rangeStr), false, false};

    // __getitem__(idx)
    auto rangeGetItem = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"idx"}, std::vector<bool>{false}, "__getitem__", nullptr);
    GcObjGuard rgiGuard(rangeGetItem);
    rangeGetItem->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto& data = std::any_cast<RangeData&>(self.asInstance()->nativeData);
        int64_t idx = static_cast<int64_t>(std::round(args[0].asFloat()));
        if (idx < 0) idx += data.length;
        if (idx < 0 || idx >= data.length) JC2_THROW(ValueError, "range object index " + std::to_string(idx) + " out of range (length " + std::to_string(data.length) + ")");
        
        double val = data.start + idx * data.step;
        if (data.isInt) return Value(BigInt(static_cast<int64_t>(val)));
        return Value(val);
    });
    rangeClass->properties["__getitem__"] = {Value(rangeGetItem), false, false};

    // --- RangeIterator Class ---
    ObjClass* rangeIterClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard ricGuard(rangeIterClass);
    rangeIterClass->name = "RangeIterator";
    rangeIterClass->is_native = true;

    // __iter__() for Range
    auto rangeIter = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__iter__", nullptr);
    GcObjGuard riterGuard(rangeIter);
    rangeIter->nativeFn = std::make_any<NativeCallable>([rangeIterClass](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        ObjInstance* iterInst = GcHeap::get().allocate<ObjInstance>();
        GcObjGuard guard(iterInst);
        iterInst->classDef = rangeIterClass;
        
        RangeIterData iterData{self, 0};
        iterInst->nativeData = std::make_any<RangeIterData>(iterData);
        
        iterInst->c_nativeNext = [](ObjInstance* inst) -> Value {
            auto& iterData = std::any_cast<RangeIterData&>(inst->nativeData);
            auto& rangeData = std::any_cast<RangeData&>(iterData.rangeObj.asInstance()->nativeData);
            if (iterData.currentIndex >= rangeData.length) return Value::uninit();
            double val = rangeData.start + iterData.currentIndex * rangeData.step;
            iterData.currentIndex++;
            if (rangeData.isInt) return Value(BigInt(static_cast<int64_t>(val)));
            return Value(val);
        };
        
        // 为了让 GC 追踪 rangeObj，我们把它也放到 properties 里
        iterInst->properties["range"] = {self, false, false};

        return Value(iterInst);
    });
    rangeClass->properties["__iter__"] = {Value(rangeIter), false, false};

    // __next__() for RangeIterator
    auto rangeIterNext = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__next__", nullptr);
    GcObjGuard rinGuard(rangeIterNext);
    rangeIterNext->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto& iterData = std::any_cast<RangeIterData&>(self.asInstance()->nativeData);
        auto& rangeData = std::any_cast<RangeData&>(iterData.rangeObj.asInstance()->nativeData);
        
        if (iterData.currentIndex >= rangeData.length) {
            return Value::none();
        }
        
        double val = rangeData.start + iterData.currentIndex * rangeData.step;
        iterData.currentIndex++;
        
        if (rangeData.isInt) return Value(BigInt(static_cast<int64_t>(val)));
        return Value(val);
    });
    rangeIterClass->properties["__next__"] = {Value(rangeIterNext), false, false};

    // --- ASTNode Class (For Macros) ---
    ObjClass* astNodeClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard astGuard(astNodeClass);
    astNodeClass->name = "ASTNode";
    astNodeClass->is_native = true;

    auto astInit = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"type", "line", "props"}, std::vector<bool>{false, false, false}, "<init>", nullptr);
    astInit->defaultValues.push_back(Value("Unknown"));
    astInit->defaultValues.push_back(Value::fromInt32(0));
    astInit->defaultValues.push_back(Value::none());
    GcObjGuard astInitGuard(astInit);
    astInit->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        
        inst->properties["type"] = {args.size() > 0 ? args[0] : Value("Unknown"), false, false};
        inst->properties["line"] = {args.size() > 1 ? args[1] : Value::fromInt32(0), false, false};
        
        if (args.size() > 2 && args[2].isObjType(ObjType::DICT)) {
            auto props = static_cast<ObjDict*>(args[2].asObj());
            for (size_t _i = 0; _i < props->storageSize(); ++_i) { if (!props->isAlive(_i)) continue; const Value& k = props->keyAt(_i); const Value& v = props->values[_i];
                if (k.isString()) {
                    inst->properties[k.asString()] = {v, false, false};
                }
            }
        }
        return self;
    });
    astNodeClass->initFn = {Value(astInit), false, false};

    // --- Token Class (For Syntax Macros) ---
    ObjClass* tokenClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard tokenGuard(tokenClass);
    tokenClass->name = "Token";
    tokenClass->is_native = true;

    auto tokenInit = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"type", "lexeme", "line", "position"}, std::vector<bool>{false, false, false, false}, "<init>", nullptr);
    tokenInit->defaultValues.push_back(Value::fromInt32(0)); // line
    tokenInit->defaultValues.push_back(Value::fromInt32(0)); // position
    GcObjGuard tokenInitGuard(tokenInit);
    tokenInit->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        
        inst->properties["type"] = {args.size() > 0 ? args[0] : Value("Unknown"), false, false};
        inst->properties["lexeme"] = {args.size() > 1 ? args[1] : Value(""), false, false};
        inst->properties["line"] = {args.size() > 2 ? args[2] : Value::fromInt32(0), false, false};
        inst->properties["position"] = {args.size() > 3 ? args[3] : Value::fromInt32(0), false, false};
        
        return self;
    });
    tokenClass->initFn = {Value(tokenInit), false, false};

    auto tokenRepr = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__repr__", nullptr);
    GcObjGuard tokenReprGuard(tokenRepr);
    tokenRepr->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        std::string typeStr = "Unknown";
        std::string lexeme = "";
        int line = 0;
        int position = 0;
        
        auto itType = inst->properties.find("type");
        if (itType != inst->properties.end()) {
            Value tVal = itType->second.val;
            typeStr = tVal.isString() ? tVal.asString() : tVal.toRepr();
        }
        
        auto itLex = inst->properties.find("lexeme");
        if (itLex != inst->properties.end()) {
            Value lVal = itLex->second.val;
            lexeme = lVal.isString() ? lVal.asString() : lVal.toRepr();
        }
        
        auto itLine = inst->properties.find("line");
        if (itLine != inst->properties.end()) {
            Value lineVal = itLine->second.val;
            if (lineVal.isNumber()) line = static_cast<int>(lineVal.asFloat());
        }
        
        auto itPos = inst->properties.find("position");
        if (itPos != inst->properties.end()) {
            Value posVal = itPos->second.val;
            if (posVal.isNumber()) position = static_cast<int>(posVal.asFloat());
        }
        
        std::ostringstream oss;
        oss << "Token(\"" << typeStr << "\", \"" << lexeme << "\", " << line << ", " << position << ")";
        return Value(oss.str());
    });
    tokenClass->properties["__repr__"] = {Value(tokenRepr), false, false};
    tokenClass->properties["__str__"] = {Value(tokenRepr), false, false};

    // --- TokenStream Class ---
    ObjClass* tokenStreamClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard tsGuard(tokenStreamClass);
    tokenStreamClass->name = "TokenStream";
    tokenStreamClass->is_native = true;

    auto tsInit = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"tokens"}, std::vector<bool>{false}, "<init>", nullptr);
    GcObjGuard tsInitGuard(tsInit);
    tsInit->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        
        if (args.empty() || !args[0].isObjType(ObjType::LIST)) {
            JC2_THROW(TypeError, "TokenStream init expects a list of Tokens.");
        }
        inst->properties["_tokens"] = {args[0], false, false};
        inst->properties["cursor"] = {Value::fromInt32(0), false, false};
        return self;
    });
    tokenStreamClass->initFn = {Value(tsInit), false, false};

    auto tsTokens = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "tokens", nullptr);
    GcObjGuard tsTokensGuard(tsTokens);
    tsTokens->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        return inst->properties["_tokens"].val;
    });
    tokenStreamClass->properties["tokens"] = {Value(tsTokens), false, false};

    auto tsPeek = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "peek", nullptr);
    GcObjGuard tsPeekGuard(tsPeek);
    tsPeek->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        if (cursor >= static_cast<int>(list->vec.size())) {
            Token eofTok(TokenType::END_OF_FILE, "", 0, 0);
            return VM::activeVM->makeTokenInstance(eofTok);
        }
        return list->vec[cursor];
    });
    tokenStreamClass->properties["peek"] = {Value(tsPeek), false, false};

    auto tsAdvance = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "advance", nullptr);
    GcObjGuard tsAdvanceGuard(tsAdvance);
    tsAdvance->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        if (cursor >= static_cast<int>(list->vec.size())) {
            Token eofTok(TokenType::END_OF_FILE, "", 0, 0);
            return VM::activeVM->makeTokenInstance(eofTok);
        }
        Value ret = list->vec[cursor];
        inst->properties["cursor"].val = Value::fromInt32(cursor + 1);
        return ret;
    });
    tokenStreamClass->properties["advance"] = {Value(tsAdvance), false, false};

    auto tsPrevious = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "previous", nullptr);
    GcObjGuard tsPreviousGuard(tsPrevious);
    tsPrevious->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        if (cursor <= 0) {
            JC2_THROW(LexerError, "No previous token.");
        }
        return list->vec[cursor - 1];
    });
    tokenStreamClass->properties["previous"] = {Value(tsPrevious), false, false};

    auto tsIsAtEnd = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "isAtEnd", nullptr);
    GcObjGuard tsIsAtEndGuard(tsIsAtEnd);
    tsIsAtEnd->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        return Value(cursor >= static_cast<int>(list->vec.size()));
    });
    tokenStreamClass->properties["isAtEnd"] = {Value(tsIsAtEnd), false, false};

    auto tsMatch = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"type"}, std::vector<bool>{false}, "match", nullptr);
    GcObjGuard tsMatchGuard(tsMatch);
    tsMatch->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        if (cursor >= static_cast<int>(list->vec.size())) return Value(false);
        
        Value tokVal = list->vec[cursor];
        if (!tokVal.isInstance() || tokVal.asInstance()->classDef->name != "Token") return Value(false);
        
        auto tokInst = tokVal.asInstance();
        Value typeVal = tokInst->properties["type"].val;
        std::string typeStr = typeVal.isString() ? typeVal.asString() : typeVal.toRepr();
        
        std::string expectedType = args[0].isString() ? args[0].asString() : args[0].toRepr();
        
        if (typeStr == expectedType) {
            inst->properties["cursor"].val = Value::fromInt32(cursor + 1);
            return Value(true);
        }
        return Value(false);
    });
    tokenStreamClass->properties["match"] = {Value(tsMatch), false, false};

    auto tsConsume = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"type", "msg"}, std::vector<bool>{false, false}, "consume", nullptr);
    GcObjGuard tsConsumeGuard(tsConsume);
    tsConsume->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        std::string expectedType = args[0].isString() ? args[0].asString() : args[0].toRepr();
        std::string errMsg = args[1].isString() ? args[1].asString() : args[1].toRepr();
        
        if (cursor >= static_cast<int>(list->vec.size())) {
            JC2_THROW(RuntimeError, errMsg);
        }
        
        Value tokVal = list->vec[cursor];
        if (!tokVal.isInstance() || tokVal.asInstance()->classDef->name != "Token") {
            JC2_THROW(RuntimeError, errMsg);
        }
        
        auto tokInst = tokVal.asInstance();
        Value typeVal = tokInst->properties["type"].val;
        std::string typeStr = typeVal.isString() ? typeVal.asString() : typeVal.toRepr();
        
        if (typeStr == expectedType) {
            inst->properties["cursor"].val = Value::fromInt32(cursor + 1);
            return tokVal;
        }
        JC2_THROW(RuntimeError, errMsg);
    });
    tokenStreamClass->properties["consume"] = {Value(tsConsume), false, false};

    auto tsInsert = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"idx", "token"}, std::vector<bool>{false, false}, "insert", nullptr);
    GcObjGuard tsInsertGuard(tsInsert);
    tsInsert->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        int idx = static_cast<int>(std::round(args[0].asFloat()));
        if (idx < 0) idx += static_cast<int>(list->vec.size());
        if (idx < 0 || idx > static_cast<int>(list->vec.size())) JC2_THROW(LexerError, "Insert index " + std::to_string(idx) + " out of bounds (size " + std::to_string(list->vec.size()) + ").");
        
        Value tokVal = args[1];
        if (!tokVal.isInstance() || tokVal.asInstance()->classDef->name != "Token") {
            JC2_THROW(TypeError, "Expected a Token instance.");
        }
        auto tokInst = tokVal.asInstance();
        std::string typeStr = tokInst->properties["type"].val.asString();
        std::string lexeme = tokInst->properties["lexeme"].val.asString();
        
        TokenType tType = stringToTokenType(typeStr);
        if (tType != TokenType::IDENTIFIER && tType != TokenType::STRING && tType != TokenType::FSTRING && tType != TokenType::RSTRING &&
            tType != TokenType::NEWLINE && tType != TokenType::END_OF_FILE && tType != TokenType::ERROR) {
            jc::Lexer testLexer(lexeme, "");
            auto testTokens = testLexer.tokenize();
            if (testTokens.size() != 2 || testTokens[0].type != tType) {
                JC2_THROW(TypeError, "Token type '" + typeStr + "' does not match its lexeme '" + lexeme + "'.");
            }
        }
        
        list->mut().insert(list->mut().begin() + idx, tokVal);
        
        if (idx <= cursor) {
            inst->properties["cursor"].val = Value::fromInt32(cursor + 1);
        }
        return self;
    });
    tokenStreamClass->properties["insert"] = {Value(tsInsert), false, false};

    auto tsSet = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"idx", "token"}, std::vector<bool>{false, false}, "set", nullptr);
    GcObjGuard tsSetGuard(tsSet);
    tsSet->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        
        int idx = static_cast<int>(std::round(args[0].asFloat()));
        if (idx < 0) idx += static_cast<int>(list->vec.size());
        if (idx < 0 || idx >= static_cast<int>(list->vec.size())) JC2_THROW(LexerError, "Set index " + std::to_string(idx) + " out of bounds (size " + std::to_string(list->vec.size()) + ").");
        
        Value tokVal = args[1];
        if (!tokVal.isInstance() || tokVal.asInstance()->classDef->name != "Token") {
            JC2_THROW(TypeError, "Expected a Token instance.");
        }
        auto tokInst = tokVal.asInstance();
        std::string typeStr = tokInst->properties["type"].val.asString();
        std::string lexeme = tokInst->properties["lexeme"].val.asString();
        
        TokenType tType = stringToTokenType(typeStr);
        if (tType != TokenType::IDENTIFIER && tType != TokenType::STRING && tType != TokenType::FSTRING && tType != TokenType::RSTRING &&
            tType != TokenType::NEWLINE && tType != TokenType::END_OF_FILE && tType != TokenType::ERROR) {
            jc::Lexer testLexer(lexeme, "");
            auto testTokens = testLexer.tokenize();
            if (testTokens.size() != 2 || testTokens[0].type != tType) {
                JC2_THROW(TypeError, "Token type '" + typeStr + "' does not match its lexeme '" + lexeme + "'.");
            }
        }
        
        list->mut()[idx] = tokVal;
        return self;
    });
    tokenStreamClass->properties["set"] = {Value(tsSet), false, false};

    auto tsRemove = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"idx"}, std::vector<bool>{false}, "remove", nullptr);
    GcObjGuard tsRemoveGuard(tsRemove);
    tsRemove->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        int idx = static_cast<int>(std::round(args[0].asFloat()));
        if (idx < 0) idx += static_cast<int>(list->vec.size());
        if (idx < 0 || idx >= static_cast<int>(list->vec.size())) JC2_THROW(LexerError, "Remove index " + std::to_string(idx) + " out of bounds (size " + std::to_string(list->vec.size()) + ").");
        
        list->mut().erase(list->mut().begin() + idx);
        
        if (idx < cursor) {
            inst->properties["cursor"].val = Value::fromInt32(cursor - 1);
        }
        return self;
    });
    tokenStreamClass->properties["remove"] = {Value(tsRemove), false, false};

    auto tsParse = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "parse", nullptr);
    GcObjGuard tsParseGuard(tsParse);
    tsParse->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        std::vector<Token> tokens;
        for (size_t i = cursor; i < list->vec.size(); ++i) {
            const auto& v = list->vec[i];
            if (!v.isInstance() || v.asInstance()->classDef->name != "Token") JC2_THROW(TypeError, "TokenStream contains non-Token elements.");
            auto tokInst = v.asInstance();
            std::string typeStr = tokInst->properties["type"].val.asString();
            std::string lexeme = tokInst->properties["lexeme"].val.asString();
            int line = tokInst->properties["line"].val.asInt32();
            int pos = tokInst->properties["position"].val.asInt32();
            
            TokenType tType = stringToTokenType(typeStr);
            tokens.emplace_back(tType, lexeme, pos, line);
        }
        tokens.emplace_back(TokenType::END_OF_FILE, "", 0, 0);
        
        Parser parser(tokens);
        auto ast = parser.parse();
        
        inst->properties["cursor"].val = Value::fromInt32(static_cast<int32_t>(list->vec.size()));
        
        if (auto* block = dynamic_cast<Block*>(ast.get())) {
            if (block->statements.size() == 1) {
                return AST_to_JC2(block->statements[0].get());
            } else {
                ObjList* retList = GcHeap::get().allocate<ObjList>();
                GcObjGuard guard(retList);
                for (const auto& stmt : block->statements) {
                    retList->vec.push_back(AST_to_JC2(stmt.get()));
                }
                return Value(retList);
            }
        }
        return AST_to_JC2(ast.get());
    });
    tokenStreamClass->properties["parse"] = {Value(tsParse), false, false};

    auto tsParseOne = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "parseOne", nullptr);
    GcObjGuard tsParseOneGuard(tsParseOne);
    tsParseOne->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
        Value self = helpers::nativeSelfStack.back();
        auto inst = self.asInstance();
        Value tokensVal = inst->properties["_tokens"].val;
        ObjList* list = static_cast<ObjList*>(tokensVal.asObj());
        int cursor = inst->properties["cursor"].val.asInt32();
        
        if (cursor >= static_cast<int>(list->vec.size())) {
            JC2_THROW(LexerError, "Cannot parse past end of stream.");
        }

        std::vector<Token> tokens;
        for (size_t i = cursor; i < list->vec.size(); ++i) {
            const auto& v = list->vec[i];
            if (!v.isInstance() || v.asInstance()->classDef->name != "Token") JC2_THROW(TypeError, "TokenStream contains non-Token elements.");
            auto tokInst = v.asInstance();
            std::string typeStr = tokInst->properties["type"].val.asString();
            std::string lexeme = tokInst->properties["lexeme"].val.asString();
            int line = tokInst->properties["line"].val.asInt32();
            int pos = tokInst->properties["position"].val.asInt32();
            
            TokenType tType = stringToTokenType(typeStr);
            tokens.emplace_back(tType, lexeme, pos, line);
        }
        tokens.emplace_back(TokenType::END_OF_FILE, "", 0, 0);
        
        Parser parser(tokens);
        auto ast = parser.parseStatementOrBlock();
        
        inst->properties["cursor"].val = Value::fromInt32(cursor + parser.getCurrent());
        
        return AST_to_JC2(ast.get());
    });
    tokenStreamClass->properties["parseOne"] = {Value(tsParseOne), false, false};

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

    // --- BaseNum Class (math.BaseNum) ---
    ObjClass* baseNumClass = GcHeap::get().allocate<ObjClass>();
    GcObjGuard bnClassGuard(baseNumClass);
    baseNumClass->name = "BaseNum";
    baseNumClass->is_native = true;

    auto newBaseInstance = [baseNumClass](const BaseNum& b) -> Value {
        auto inst = GcHeap::get().allocate<ObjInstance>();
        Value res(inst);
        GcValueGuard guard(res);
        inst->classDef = baseNumClass;
        inst->nativeData = std::make_any<BaseNum>(b);
        inst->is_frozen = true;
        return res;
    };

    auto otherToBase = [baseNumClass](const Value& other, int radix) -> BaseNum {
        if (other.isInstance() && other.asInstance()->classDef == baseNumClass) {
            return std::any_cast<BaseNum&>(other.asInstance()->nativeData);
        }
        return BaseNum(other.asBigInt(), radix);
    };

    // <init>(val, r)
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"val", "r"}, std::vector<bool>{false, false}, "<init>", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>& args) -> Value {
            Value self = helpers::nativeSelfStack.back();
            auto inst = self.asInstance();
            inst->nativeData = std::make_any<BaseNum>(BaseNum(args[0].asBigInt(), static_cast<int>(std::round(args[1].asFloat()))));
            inst->is_frozen = true;
            return self;
        });
        baseNumClass->initFn = {Value(fn), false, false};
    }

    // 二元算术/位运算
    auto bindBin = [&](const std::string& name, const std::function<BaseNum(const BaseNum&, const BaseNum&)>& op) {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"other"}, std::vector<bool>{false}, name, nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([op, baseNumClass](const std::vector<Value>& args) -> Value {
            Value self = helpers::nativeSelfStack.back();
            BaseNum& a = std::any_cast<BaseNum&>(self.asInstance()->nativeData);
            const Value& other = args[0];
            BaseNum b = (other.isInstance() && other.asInstance()->classDef == baseNumClass)
                ? std::any_cast<BaseNum&>(other.asInstance()->nativeData)
                : BaseNum(other.asBigInt(), a.getRadix());
            auto inst = GcHeap::get().allocate<ObjInstance>();
            Value res(inst);
            GcValueGuard guard(res);
            inst->classDef = baseNumClass;
            inst->nativeData = std::make_any<BaseNum>(op(a, b));
            inst->is_frozen = true;
            return res;
        });
        baseNumClass->properties[name] = {Value(fn), false, false};
    };

    bindBin("__add__", [](const BaseNum& a, const BaseNum& b) { return a + b; });
    bindBin("__sub__", [](const BaseNum& a, const BaseNum& b) { return a - b; });
    bindBin("__mul__", [](const BaseNum& a, const BaseNum& b) { return a * b; });
    bindBin("__div__", [](const BaseNum& a, const BaseNum& b) { return a / b; });
    bindBin("__mod__", [](const BaseNum& a, const BaseNum& b) { return a % b; });
    bindBin("__pow__", [](const BaseNum& a, const BaseNum& b) { return a ^ b; });
    bindBin("__bitand__", [](const BaseNum& a, const BaseNum& b) { return a.bitAnd(b); });
    bindBin("__bitor__", [](const BaseNum& a, const BaseNum& b) { return a.bitOr(b); });
    bindBin("__bitxor__", [](const BaseNum& a, const BaseNum& b) { return a.bitXor(b); });
    bindBin("__lshift__", [](const BaseNum& a, const BaseNum& b) { return a.shiftLeft(static_cast<int>(b.getValue().toFloat())); });
    bindBin("__rshift__", [](const BaseNum& a, const BaseNum& b) { return a.shiftRight(static_cast<int>(b.getValue().toFloat())); });

    // 一元运算
    auto bindUnary = [&](const std::string& name, const std::function<BaseNum(const BaseNum&)>& op) {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, name, nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([op, baseNumClass](const std::vector<Value>&) -> Value {
            Value self = helpers::nativeSelfStack.back();
            BaseNum& a = std::any_cast<BaseNum&>(self.asInstance()->nativeData);
            auto inst = GcHeap::get().allocate<ObjInstance>();
            Value res(inst);
            GcValueGuard guard(res);
            inst->classDef = baseNumClass;
            inst->nativeData = std::make_any<BaseNum>(op(a));
            inst->is_frozen = true;
            return res;
        });
        baseNumClass->properties[name] = {Value(fn), false, false};
    };

    bindUnary("__neg__", [](const BaseNum& a) { return -a; });
    bindUnary("__bitnot__", [](const BaseNum& a) { return a.bitNot(); });

    // 比较
    auto bindCmp = [&](const std::string& name, const std::function<bool(const BaseNum&, const BaseNum&)>& op) {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"other"}, std::vector<bool>{false}, name, nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([op, baseNumClass](const std::vector<Value>& args) -> Value {
            Value self = helpers::nativeSelfStack.back();
            BaseNum& a = std::any_cast<BaseNum&>(self.asInstance()->nativeData);
            const Value& other = args[0];
            BaseNum b = (other.isInstance() && other.asInstance()->classDef == baseNumClass)
                ? std::any_cast<BaseNum&>(other.asInstance()->nativeData)
                : BaseNum(other.asBigInt(), a.getRadix());
            return Value(op(a, b));
        });
        baseNumClass->properties[name] = {Value(fn), false, false};
    };

    bindCmp("__eq__", [](const BaseNum& a, const BaseNum& b) { return a.getValue() == b.getValue(); });
    bindCmp("__lt__", [](const BaseNum& a, const BaseNum& b) { return a.getValue() < b.getValue(); });

    // __str__ / __repr__
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__str__", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
            Value self = helpers::nativeSelfStack.back();
            return Value(std::any_cast<BaseNum&>(self.asInstance()->nativeData).toString());
        });
        baseNumClass->properties["__str__"] = {Value(fn), false, false};
        baseNumClass->properties["__repr__"] = {Value(fn), false, false};
    }

    // __hash__
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "__hash__", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
            Value self = helpers::nativeSelfStack.back();
            return Value(std::any_cast<BaseNum&>(self.asInstance()->nativeData).getValue());
        });
        baseNumClass->properties["__hash__"] = {Value(fn), false, false};
    }

    // 实例方法：changeBase(r) / data() / digits()
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"r"}, std::vector<bool>{false}, "changeBase", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([baseNumClass](const std::vector<Value>& args) -> Value {
            Value self = helpers::nativeSelfStack.back();
            BaseNum& a = std::any_cast<BaseNum&>(self.asInstance()->nativeData);
            auto inst = GcHeap::get().allocate<ObjInstance>();
            Value res(inst);
            GcValueGuard guard(res);
            inst->classDef = baseNumClass;
            inst->nativeData = std::make_any<BaseNum>(BaseNum(a.getValue(), static_cast<int>(std::round(args[0].asFloat()))));
            inst->is_frozen = true;
            return res;
        });
        baseNumClass->properties["changeBase"] = {Value(fn), false, false};
    }
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "data", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
            Value self = helpers::nativeSelfStack.back();
            return Value(std::any_cast<BaseNum&>(self.asInstance()->nativeData).getValue());
        });
        baseNumClass->properties["data"] = {Value(fn), false, false};
    }
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, "digits", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([](const std::vector<Value>&) -> Value {
            Value self = helpers::nativeSelfStack.back();
            return Value::fromInt32(static_cast<int32_t>(std::any_cast<BaseNum&>(self.asInstance()->nativeData).digitCount()));
        });
        baseNumClass->properties["digits"] = {Value(fn), false, false};
    }
    // 类方法：fromString(str, r)
    {
        auto fn = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{"str", "r"}, std::vector<bool>{false, false}, "fromString", nullptr);
        GcObjGuard g(fn);
        fn->nativeFn = std::make_any<NativeCallable>([baseNumClass](const std::vector<Value>& args) -> Value {
            BaseNum b = BaseNum::fromString(args[0].asString(), static_cast<int>(std::round(args[1].asFloat())));
            auto inst = GcHeap::get().allocate<ObjInstance>();
            Value res(inst);
            GcValueGuard guard(res);
            inst->classDef = baseNumClass;
            inst->nativeData = std::make_any<BaseNum>(b);
            inst->is_frozen = true;
            return res;
        });
        baseNumClass->properties["fromString"] = {Value(fn), false, false, false, true, false}; // class method: is_static
    }

    // 注册到全局
    VM::activeVM->registerBuiltinValue("range", Value(rangeClass));
    VM::activeVM->registerBuiltinValue("<range_iterator>", Value(rangeIterClass));
    VM::activeVM->registerBuiltinValue("ASTNode", Value(astNodeClass));
    VM::activeVM->registerBuiltinValue("Token", Value(tokenClass));
    VM::activeVM->registerBuiltinValue("TokenStream", Value(tokenStreamClass));
    VM::activeVM->registerBuiltinValue("Exception", Value(exceptionClass));
    VM::activeVM->exceptionClass = exceptionClass;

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

    VM::activeVM->registerBuiltinValue("BaseNum", Value(baseNumClass));
}

} // namespace jc
