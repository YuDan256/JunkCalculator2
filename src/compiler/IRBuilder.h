#ifndef JC2_COMPILER_IRBUILDER_H
#define JC2_COMPILER_IRBUILDER_H

#include "IR.h"
#include "../vm/Bytecode.h"
#include "../frontend/Expr.h"
#include "Resolver.h"
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
#include <stdexcept>
#include <functional>

namespace jc {

class IRBuilder : public ExprVisitor {
private:
    IRGraph* graph;
    std::vector<std::shared_ptr<CompiledFunction>>* compiledFunctions;
    
    // Sea of Nodes 构建状态
    IRNode* currentSeq;     // 最近生成的指令/值节点（顺序链）
    IRNode* currentControl; // 最近的真实 CFG 节点
    IRNode* seqCursor;      // 序列链游标
    IRNode* lastValue;      // 上一个表达式计算出的数据节点

    // 简单的局部变量环境 (用于初步的 SSA 构建)
    // 变量名 -> 当前定义该变量的 IRNode
    std::vector<std::unordered_map<std::string, IRNode*>> envStack;
    std::vector<int> deferCounts;
    std::unordered_set<const DestructAssign*> discardedDestructAssigns;
    // 循环体的值不被消费：body 是 Block 时，块内所有解构赋值都可视为 discarded。
    bool discardBlockValue = false;
    int activeTryCount = 0;
    // ★ 当前正在求值 `return f(...)` 的被调表达式：下一次 visitCall 若命中，
    //   就把这次调用标成 TailCall（EOF 后由 VM 做帧复用）。
    bool tailCallPosition = false;
    // A defer must run after the return value is evaluated; frame-reusing
    // tail calls would reorder it, so such functions keep ordinary calls.
    bool currentFunctionHasDefer = false;

    std::vector<std::unordered_set<std::string>> localVarsStack;
    std::vector<std::unordered_set<std::string>> constVarsStack;

    struct ClassContext {
        std::string name;
        std::unordered_set<std::string> privateMembers;
    };
    std::vector<ClassContext> classStack;
    // True while compiling code lexically inside a class/trait body.
    // Nested lambdas inherit it, so their private access stays lexical.
    bool allowPrivateAccess = false;
    bool isInitMethod = false;
    std::vector<ClassDefExpr::PropertyDef*>* instancePropertiesToInit = nullptr;
    bool hasCalledSuperInit = false;
    bool hasCalledSuperFinalize = false;

    void pushScope() {
        envStack.emplace_back();
        deferCounts.push_back(0);
        localVarsStack.push_back(currentLocalVars);
        constVarsStack.push_back(currentConstVars);
    }

    void popScope() {
        int dCount = deferCounts.back();
        deferCounts.pop_back();
        if (dCount > 0) {
            IRNode* runNode = graph->createNode(IROp::RunDefers);
            runNode->payload1 = dCount;
            runNode->setControl(currentSeq);
            currentSeq = runNode;
        }
        envStack.pop_back();
        currentLocalVars = localVarsStack.back();
        localVarsStack.pop_back();
        currentConstVars = constVarsStack.back();
        constVarsStack.pop_back();
    }

    IRBuilder* parent = nullptr;
    CompiledFunction* currentFunction = nullptr;

    // A synthesized top-level function (sys.compileCode/compileFile) is still
    // the script root for state/ref-upvalue purposes. Ordinary nested
    // functions have their own names and are allowed to declare state.
    bool isTopLevelCodeContext() const {
        return !currentFunction ||
               currentFunction->name == "<compiled_code>" ||
               currentFunction->name == "<compiled_file>";
    }

    IRNode* readVariable(const std::string& name, ResolvedSym sym);
public:
    struct UpvalueTarget {
        int index;
        bool isLocal;
        IRNode* localNode;
    };
    std::vector<UpvalueTarget> upvalueTargets;
private:
    void writeVariable(const std::string& name, IRNode* value, ResolvedSym sym, bool isExplicitLocal = false, bool isExplicitConst = false);
    void declareVariable(const std::string& name, IRNode* value);
    
    IRNode* getLocalNode(const std::string& name);
    IRNode* createCFGNode(IROp op);
    void link(IRNode* node);
    int resolveUpvalue(const std::string& name, bool isCapturedState = false);

    struct IRLoopInfo {
        IRNode* loopNode;
        std::vector<std::unordered_map<std::string, IRNode*>> loopPhisStack;
        IRNode* breakMerge;
        std::vector<std::vector<std::unordered_map<std::string, IRNode*>>> breakEnvs;
        IRNode* continueMerge;
        std::vector<std::vector<std::unordered_map<std::string, IRNode*>>> continueEnvs;
        int tryDepthAtLoopStart;
        std::string label;
        std::vector<IRNode*> breakValues;
        std::vector<IRNode*> breakPaths;
    };
    std::vector<IRLoopInfo> loopStack;

    std::unordered_map<std::string, int> refParams;
    std::unordered_set<std::string> capturedLocals;
    std::vector<IRNode*> capturedNodesToExtend;

    struct ExitNodeInfo {
        IRNode* node = nullptr;
        std::vector<std::pair<std::string, IRNode*>> activeVars;
    };
    std::vector<ExitNodeInfo> exitNodes;

    int namespaceScopeDepth = -1;
    std::unordered_set<std::string> currentLocalVars;
    std::unordered_set<std::string> currentConstVars;

    std::shared_ptr<Expr> currentReturnTypeHint;
    void hoistBlock(Block* block);
    void buildFunctionParams(const std::vector<Token>& params, const std::vector<std::shared_ptr<Expr>>& defaultExprs, const std::string& restName, const std::vector<bool>& paramIsRef, const std::vector<bool>& paramIsConst, const std::vector<std::shared_ptr<Expr>>& typeHints, const std::vector<Token>& kwargParams = {}, const std::vector<bool>& kwargIsRef = {}, const std::vector<bool>& kwargIsConst = {}, const std::vector<std::shared_ptr<Expr>>& kwargDefaultExprs = {}, const std::vector<std::shared_ptr<Expr>>& kwargTypes = {}, const std::string& kwargsName = "");
    struct StagedBinding {
        std::string name;
        IRNode* value = nullptr;
        ResolvedSym sym;
        ScopeModifier mod = ScopeModifier::None;
        bool isConst = false;
    };

    struct StagedPattern {
        IRNode* success = nullptr;
        std::vector<StagedBinding> bindings;
    };

    StagedPattern stagePattern(Pattern* pat, IRNode* value, IRNode* failMerge,
                               ScopeModifier patternMod, bool patternConst,
                               bool isAssignment, bool skipUninitGuard);
    void commitPattern(const StagedPattern& staged);
    StagedPattern mergeAlternatives(const std::vector<StagedPattern>& alternatives, IRNode* control);
    IRNode* emitMatchError(Pattern* pat, IRNode* control);
    void buildPatternMatch(Pattern* pat, IRNode* valNode, IRNode* failMerge, ScopeModifier globalMod = ScopeModifier::None, bool globalConst = false, bool isAssignment = false, bool skipUninitGuard = false);
    bool stagingPatternBindings_ = false;
    std::unordered_map<std::string, IRNode*> stagingBindingValues_;
    void buildCompClause(CompExprBase* expr, size_t clauseIdx, IRNode* accNode, IROp appendOp);
    void buildSetCompClause(SetCompExpr* expr, size_t clauseIdx, IRNode* setNode);
    void buildDictCompClause(DictCompExpr* expr, size_t clauseIdx, IRNode* dictNode);
    IRNode* emitUninitCheck(IRNode* value, const std::string& name);

    [[noreturn]] void error(const std::string& message) const {
        JC2_THROW(SyntaxError, "[Line " + std::to_string(graph->currentLine) + "] " + message);
    }

    [[noreturn]] void error(int line, const std::string& message) const {
        JC2_THROW(SyntaxError, "[Line " + std::to_string(line) + "] " + message);
    }

    void recordExitNode(IRNode* node) {
        ExitNodeInfo info;
        info.node = node;
        for (const auto& scope : envStack) {
            for (const auto& pair : scope) {
                info.activeVars.push_back(pair);
            }
        }
        exitNodes.push_back(info);
    }

public:
    const std::unordered_map<Expr*, ResolvedSym>* exprSymbols = nullptr;
    const std::unordered_map<Pattern*, ResolvedSym>* patternSymbols = nullptr;
    const std::unordered_map<DeleteExpr*, std::vector<ResolvedSym>>* deleteSyms = nullptr;

    // 顶层 const enum 的成员值：A.OK 可直接折叠成常量
    std::unordered_map<std::string, std::unordered_map<std::string, Value>> globalEnumFields;
    std::unordered_map<std::string, IRNode*> globalValueNodes;
    std::unordered_map<std::string, IRNode*> classValueNodes;
    std::unordered_map<std::string, IRNode*> namedValueNodes;

    struct NamespaceMemberScope {
        std::unordered_map<std::string, IRNode*> members;
    };
    std::vector<NamespaceMemberScope> namespaceMemberScopes;

    // 宏定义等 VM 内部生成的 AST 编译时置 true，跳过 <...> 保留名检查（<macro_temp_xxx> 等）。
    bool allowInternalNames = false;

    explicit IRBuilder(IRGraph* graph, std::vector<std::shared_ptr<CompiledFunction>>* compiledFunctions = nullptr, IRBuilder* parent = nullptr, CompiledFunction* currentFunction = nullptr, const std::unordered_map<Expr*, ResolvedSym>* exprSymbols = nullptr, const std::unordered_map<Pattern*, ResolvedSym>* patternSymbols = nullptr, const std::unordered_map<DeleteExpr*, std::vector<ResolvedSym>>* deleteSyms = nullptr);
    void build(Expr* ast);

    void visitBinary(Binary* expr) override;
    void visitUnary(Unary* expr) override;
    void visitLiteral(Literal* expr) override;
    void visitVariable(Variable* expr) override;
    void visitAssign(Assign* expr) override;
    void visitCall(Call* expr) override;
    void visitMatrixNode(MatrixNode* expr) override;
    void visitListNode(ListNode* expr) override;
    void visitBlock(Block* expr) override;
    void visitIfExpr(IfExpr* expr) override;
    void visitWhileExpr(WhileExpr* expr) override;
    void visitForExpr(ForExpr* expr) override;
    void visitBreakExpr(BreakExpr* expr) override;
    void visitContinueExpr(ContinueExpr* expr) override;
    void visitReturnExpr(ReturnExpr* expr) override;
    void visitYieldExpr(YieldExpr* expr) override;
    void visitSpawnExpr(SpawnExpr* expr) override;
    void visitIndexAccess(IndexAccess* expr) override;
    void visitIndexAssign(IndexAssign* expr) override;
    void visitLocalDecl(LocalDecl* expr) override;
    void visitRefDecl(RefDecl* expr) override;
    void visitStateDecl(StateDecl* expr) override;
    void visitConstDecl(ConstDecl* expr) override;
    void visitDeleteExpr(DeleteExpr* expr) override;
    void visitCompoundAssign(CompoundAssign* expr) override;
    void visitLambdaExpr(LambdaExpr* expr) override;
    void visitInvokeExpr(InvokeExpr* expr) override;
    void visitForInExpr(ForInExpr* expr) override;
    void visitThrowExpr(ThrowExpr* expr) override;
    void visitTryCatchExpr(TryCatchExpr* expr) override;
    void visitImportExpr(ImportExpr* expr) override;
    void visitIncludeExpr(IncludeExpr* expr) override;
    void visitClassDefExpr(ClassDefExpr* expr) override;
    void visitNamespaceDecl(NamespaceDecl* expr) override;
    void visitEnumDefExpr(EnumDefExpr* expr) override;
    void visitDotAccess(DotAccess* expr) override;
    void visitDotAssign(DotAssign* expr) override;
    void visitMethodCallExpr(MethodCallExpr* expr) override;
    void visitSuperExpr(SuperExpr* expr) override;
    void visitSelfExpr(SelfExpr* expr) override;
    void visitContextKeywordExpr(ContextKeywordExpr* expr) override;
    void visitDestructAssign(DestructAssign* expr) override;
    void visitFStringExpr(FStringExpr* expr) override;
    void visitMatrixCompExpr(MatrixCompExpr* expr) override;
    void visitListCompExpr(ListCompExpr* expr) override;
    void visitSetCompExpr(SetCompExpr* expr) override;
    void visitDictCompExpr(DictCompExpr* expr) override;
    void visitDictLiteral(DictLiteral* expr) override;
    void visitSetLiteral(SetLiteral* expr) override;
    void visitSliceExpr(SliceExpr* expr) override;
    void visitSequenceExpr(SequenceExpr* expr) override;
    void visitMatchExpr(MatchExpr* expr) override;
    void visitGroupingExpr(GroupingExpr* expr) override;
    void visitMacroDefExpr(MacroDefExpr* expr) override;
    void visitMacroCallExpr(MacroCallExpr* expr) override;
    void visitQuoteExpr(QuoteExpr* expr) override;
    void visitUnquoteExpr(UnquoteExpr* expr) override;
    void visitExprAssign(ExprAssign* expr) override;
    void visitDeferExpr(DeferExpr* expr) override;
    void visitKeywordArgExpr(KeywordArgExpr* expr) override;
    void visitSpreadExpr(SpreadExpr* expr) override;
    void visitTypeAssertExpr(TypeAssertExpr* expr) override;
};

} // namespace jc

#endif // JC2_COMPILER_IRBUILDER_H
