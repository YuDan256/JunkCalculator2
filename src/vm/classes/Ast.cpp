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

void registerAstClasses() {
    if (!VM::activeVM) return;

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

    VM::activeVM->registerBuiltinValue("ASTNode", Value(astNodeClass));
    VM::activeVM->registerBuiltinValue("Token", Value(tokenClass));
    VM::activeVM->registerBuiltinValue("TokenStream", Value(tokenStreamClass));
}

}  // namespace jc

