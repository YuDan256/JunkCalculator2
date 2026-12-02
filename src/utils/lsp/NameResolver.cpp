#include "NameResolver.h"
#include "../../vm/VM.h"
#include "../../vm/BuiltinRegistry.h"
#include "../../memory/Value.h"
#include "../../vm/HelpRouter.h"
#include "../../utils/json/Json.h"
#include <filesystem>
#include <climits>
#include <fstream>
#include <sstream>

namespace jc {
namespace lsp {

    static std::string objectNameOf(Expr* obj) {
        if (auto* v = dynamic_cast<Variable*>(obj)) return v->name.lexeme;
        return "";
    }

    // 提取 import 表达式的模块名：p = import xxx / p = import "xxx" / p = (xxx = import(xxx)) 脱糖
    static std::string importModuleName(Expr* e) {
        if (!e) return "";
        if (auto* imp = dynamic_cast<ImportExpr*>(e)) {
            if (auto* lit = dynamic_cast<Literal*>(imp->path.get())) return lit->value;
            if (auto* v = dynamic_cast<Variable*>(imp->path.get())) return v->name.lexeme;
            return "";
        }
        if (auto* assign = dynamic_cast<Assign*>(e)) {
            return importModuleName(assign->value.get());
        }
        return "";
    }

    // sidecar 返回类型名 → TypeSig（内置类型 + 类名）
    static TypeSig nameToTypeSig(const std::string& name) {
        if (name == "int") return TypeSig::bt(BuiltinType::INT);
        if (name == "float") return TypeSig::bt(BuiltinType::FLOAT);
        if (name == "string") return TypeSig::bt(BuiltinType::STRING);
        if (name == "bool") return TypeSig::bt(BuiltinType::BOOL);
        if (name == "list") return TypeSig::bt(BuiltinType::LIST);
        if (name == "dict") return TypeSig::bt(BuiltinType::DICT);
        if (name == "set") return TypeSig::bt(BuiltinType::SET);
        if (name == "fraction") return TypeSig::bt(BuiltinType::FRACTION);
        if (name == "complex") return TypeSig::bt(BuiltinType::COMPLEX);
        if (name == "symbolic") return TypeSig::bt(BuiltinType::SYMBOLIC);
        if (name == "matrix") return TypeSig::of({ BuiltinType::REALMAT, BuiltinType::COMPLEXMAT, BuiltinType::SYMMAT });
        if (name == "function") return TypeSig::bt(BuiltinType::FUNC);
        if (name == "type") return TypeSig::bt(BuiltinType::TYPE_DEF);
        if (name == "slice") return TypeSig::bt(BuiltinType::SLICE);
        return TypeSig::cls(name);  // 用户类名（Image/Bytes 等）
    }

    NameResolver::NameResolver(Document* doc, BuiltinIndex& index) : doc(doc), index(index) {
        globalScope.name = "<global>";
        current = &globalScope;
        // 可覆盖的预置全局变量（当普通变量，不报 shadowing）
        declare("PI", UserSymbol::Variable, 0, 0, "float");
        declare("E", UserSymbol::Variable, 0, 0, "float");
        declare("i", UserSymbol::Variable, 0, 0, "complex");
        declare("I", UserSymbol::Variable, 0, 0, "complex");
        declare("ANS", UserSymbol::Variable, 0, 0, "any");
    }

    void NameResolver::resolve(Expr* root) {
        if (root) root->accept(*this);
    }

    const NameRes* NameResolver::resolveAt(Expr* node) const {
        auto it = nameRes.find(node);
        return it != nameRes.end() ? &it->second : nullptr;
    }

    const NameRes* NameResolver::resolveAtPos(const Position& pos) const {
        int offset = doc->positionToOffset(pos);
        // 声明名范围匹配（函数名/变量名等非 Expr 节点，如 `test() = {...}` 的 test，整名有效）
        for (const auto& [startPos, res] : declaredAt) {
            int endPos = res.user ? startPos + (int)res.user->name.size() : startPos + 1;
            if (startPos <= offset && offset < endPos) return &res;
        }
        const NameRes* best = nullptr;
        int bestLen = INT_MAX;
        for (const auto& [node, res] : nameRes) {
            if (node->startPos <= offset && offset < node->endPos) {
                int len = node->endPos - node->startPos;
                if (len < bestLen) { bestLen = len; best = &res; }
            }
        }
        return best;
    }

    // ---------- 作用域 ----------
    void NameResolver::enterScope(Scope* parent, Range range, bool isFunction, bool isNamespace, bool isClass) {
        auto s = std::make_unique<Scope>();
        s->parent = parent;
        s->range = range;
        s->isFunction = isFunction;
        s->isNamespace = isNamespace;
        s->isClass = isClass;
        Scope* ptr = s.get();
        parent->children.push_back(std::move(s));
        current = ptr;
    }

    void NameResolver::leaveScope() {
        if (current->parent) current = current->parent;
    }

    UserSymbol* NameResolver::declare(const std::string& name, UserSymbol::Kind kind, int startPos, int endPos,
                                      const std::string& typeHint) {
        if (!current) return nullptr;
        // shadowing 检查（排除可覆盖的预置变量 PI/E/I/ANS，排除内部名 <...>）
        static const std::unordered_set<std::string> overridable = {"PI", "E", "i", "I", "ANS"};
        if (!overridable.count(name) && name.find("<") != 0) {
            if (index.findGlobal(name)) {
                shadowWarn.push_back({ name, startPos });
            }
        }
        UserSymbol sym;
        sym.name = name;
        sym.kind = kind;
        sym.defPos = doc->offsetToPosition(startPos);
        sym.defEndPos = doc->offsetToPosition(endPos);
        sym.typeHint = typeHint;
        auto [it, inserted] = current->symbols.emplace(name, std::move(sym));
        UserSymbol* ptr = &it->second;
        // 记录声明位置（函数名/变量名等非 Expr 节点），供 hover / semanticTokens 查询
        NameRes res;
        res.origin = NameRes::User;
        res.user = ptr;
        declaredAt[startPos] = res;
        // 顶层块的直接声明（不含函数/命名空间/类内部）登记为文件级符号，供大纲视图使用
        if (inserted && current->parent == &globalScope &&
            !current->isFunction && !current->isNamespace && !current->isClass) {
            fileSymbols.push_back(ptr);
        }
        return ptr;
    }

    UserSymbol* NameResolver::findUser(const std::string& name) const {
        Scope* s = current;
        while (s) {
            auto it = s->symbols.find(name);
            if (it != s->symbols.end()) return const_cast<UserSymbol*>(&it->second);
            s = s->parent;
        }
        return nullptr;
    }

    NameRes NameResolver::resolveName(const std::string& name) {
        NameRes res;
        UserSymbol* user = findUser(name);
        if (user) {
            res.origin = NameRes::User;
            res.user = user;
            return res;
        }
        const BuiltinSymbol* b = index.findGlobal(name);
        if (b) {
            res.origin = NameRes::Builtin;
            res.builtin = b;
            return res;
        }
        res.origin = NameRes::Undefined;
        return res;
    }

    void NameResolver::record(Expr* node, const NameRes& res) {
        nameRes[node] = res;
    }

    // ---------- import：读 sidecar json（不 LoadLibrary） ----------
    void NameResolver::handleImport(ImportExpr* expr) {
        std::string moduleName;
        if (auto* lit = dynamic_cast<Literal*>(expr->path.get())) {
            moduleName = lit->value;
        } else if (auto* v = dynamic_cast<Variable*>(expr->path.get())) {
            moduleName = v->name.lexeme;
        }
        if (moduleName.empty()) return;
        if (importedModules.count(moduleName)) return;

        // 找 sidecar json（lib/xxx.json，与 xxx.dll 成对）
        std::string jsonPath = helpers::safeResolvePath(moduleName + ".json");
        std::filesystem::path p(jsonPath);
        if (!std::filesystem::is_regular_file(p)) {
            importedModules[moduleName] = {};  // 无 sidecar（.jc2 脚本 / 老 dll），符号未知
            return;
        }

        std::ifstream f(jsonPath);
        if (!f.is_open()) { importedModules[moduleName] = {}; return; }
        std::stringstream ss;
        ss << f.rdbuf();
        f.close();

        Json root;
        try {
            root = Json::parse(ss.str());
        } catch (...) {
            importedModules[moduleName] = {};
            return;
        }
        if (!root.isObject()) { importedModules[moduleName] = {}; return; }

        std::unordered_map<std::string, BuiltinSymbol> members;

        // 模块函数
        if (root.has("functions") && root["functions"].isArray()) {
            for (const auto& fn : root["functions"].arrVal) {
                if (!fn.isObject() || !fn.has("name") || !fn["name"].isString()) continue;
                BuiltinSymbol sym;
                sym.name = fn["name"].strVal;
                sym.kind = BuiltinKind::ModuleMember;
                sym.owner = moduleName;
                int minA = fn.has("minArity") && fn["minArity"].isNumber() ? static_cast<int>(fn["minArity"].numVal) : 0;
                int maxA = fn.has("maxArity") && fn["maxArity"].isNumber() ? static_cast<int>(fn["maxArity"].numVal) : 0;
                sym.hasArity = true;
                sym.minArgs = minA;
                sym.maxArgs = maxA;
                if (fn.has("rest") && fn["rest"].isString() && !fn["rest"].strVal.empty()) sym.maxArgs = -1;
                if (fn.has("params") && fn["params"].isArray()) {
                    for (const auto& prm : fn["params"].arrVal) if (prm.isString()) sym.paramNames.push_back(prm.strVal);
                }
                if (fn.has("rest") && fn["rest"].isString()) sym.restName = fn["rest"].strVal;
                if (fn.has("returnType") && fn["returnType"].isString()) sym.returnType = nameToTypeSig(fn["returnType"].strVal);
                members[sym.name] = std::move(sym);
            }
        }

        // 类（类名是模块成员）+ 方法名（收集到 importedMethods，不报未知方法）
        if (root.has("classes") && root["classes"].isArray()) {
            for (const auto& cls : root["classes"].arrVal) {
                if (!cls.isObject() || !cls.has("name") || !cls["name"].isString()) continue;
                std::string clsName = cls["name"].strVal;
                BuiltinSymbol clsSym;
                clsSym.name = clsName;
                clsSym.kind = BuiltinKind::ModuleMember;
                clsSym.owner = moduleName;
                members[clsName] = std::move(clsSym);
                if (cls.has("methods") && cls["methods"].isArray()) {
                    for (const auto& m : cls["methods"].arrVal) {
                        if (m.isObject() && m.has("name") && m["name"].isString()) importedMethods.insert(m["name"].strVal);
                    }
                }
            }
        }

        importedModules[moduleName] = std::move(members);
    }

    std::string NameResolver::extractDocstring(int) { return ""; }

    std::vector<UserSymbol*> NameResolver::visibleSymbolsAt(const Position& pos) const {
        std::vector<UserSymbol*> out;
        // 找到包含 pos 的最深作用域，收集其及祖先的符号
        std::function<void(Scope*)> walk = [&](Scope* s) {
            for (auto& [n, sym] : s->symbols) out.push_back(const_cast<UserSymbol*>(&sym));
            for (auto& c : s->children) {
                if (pos.line >= c->range.start.line && pos.line <= c->range.end.line) {
                    walk(c.get());
                    break;
                }
            }
        };
        walk(const_cast<Scope*>(&globalScope));
        return out;
    }

    std::vector<UserSymbol*> NameResolver::documentSymbols() const {
        // 顶层块会为程序体另开一个作用域，globalScope 里只有内置常量；
        // 大纲视图要列的是用户自己写的声明。
        return fileSymbols;
    }

    // ---------- hoist ----------
    static void hoistDecls(NameResolver* nr, Block* block);

    // ---------- ExprVisitor ----------
    void NameResolver::visitBlock(Block* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        // hoist 块内声明
        for (auto& stmt : e->statements) {
            if (auto* a = dynamic_cast<Assign*>(stmt.get())) {
                if (!a->isLocal && !a->isState && !a->isConst) {
                    // 全局/函数级赋值：hoist 到最近的函数/命名空间/全局
                    // 简化：声明到当前（块）作用域，由 findUser 向上可见
                }
            }
        }
        // 先声明函数/类/命名空间/局部声明（支持先引用后声明）
        for (auto& stmt : e->statements) {
            if (auto* a = dynamic_cast<Assign*>(stmt.get())) {
                if (dynamic_cast<LambdaExpr*>(a->value.get())) {
                    declare(a->name.lexeme, UserSymbol::Function, a->name.position, a->name.position + (int)a->name.lexeme.size());
                } else if (auto* cde = dynamic_cast<ClassDefExpr*>(a->value.get())) {
                    // class Foo {...} 被 Parser 解析成 Assign(name, ClassDefExpr)，必须声明为 Class 而非 Function，
                    // 否则 hover/高亮会把类识别成函数。trait 同理声明为 Trait。
                    declare(a->name.lexeme, cde->isTrait ? UserSymbol::Trait : UserSymbol::Class, a->name.position, a->name.position + (int)a->name.lexeme.size());
                } else if (dynamic_cast<EnumDefExpr*>(a->value.get())) {
                    // enum 在运行期就是命名空间，符号种类按 Namespace 记
                    declare(a->name.lexeme, UserSymbol::Namespace, a->name.position, a->name.position + (int)a->name.lexeme.size());
                }
            } else if (auto* ld = dynamic_cast<LocalDecl*>(stmt.get())) {
                declare(ld->name.lexeme, UserSymbol::Variable, ld->name.position, ld->name.position + (int)ld->name.lexeme.size());
            } else if (auto* sd = dynamic_cast<StateDecl*>(stmt.get())) {
                declare(sd->name.lexeme, UserSymbol::Variable, sd->name.position, sd->name.position + (int)sd->name.lexeme.size());
            } else if (auto* rd = dynamic_cast<RefDecl*>(stmt.get())) {
                declare(rd->name.lexeme, UserSymbol::Variable, rd->name.position, rd->name.position + (int)rd->name.lexeme.size());
            } else if (auto* cd = dynamic_cast<ConstDecl*>(stmt.get())) {
                declare(cd->name.lexeme, UserSymbol::Variable, cd->name.position, cd->name.position + (int)cd->name.lexeme.size());
            } else if (auto* cls = dynamic_cast<ClassDefExpr*>(stmt.get())) {
                // ★ 具名但不绑定的形式（class "N" {...}）不会产生变量，不能登记为符号，
                //   否则按名字查找/hover 会指向一个并不存在的变量。
                if (cls->bindsVariable && !cls->name.lexeme.empty()) {
                    declare(cls->name.lexeme, cls->isTrait ? UserSymbol::Trait : UserSymbol::Class, cls->name.position, cls->name.position + (int)cls->name.lexeme.size());
                }
            } else if (auto* ns = dynamic_cast<NamespaceDecl*>(stmt.get())) {
                if (ns->bindsVariable && !ns->name.lexeme.empty()) {
                    declare(ns->name.lexeme, UserSymbol::Namespace, ns->name.position, ns->name.position + (int)ns->name.lexeme.size());
                }
            } else if (auto* en = dynamic_cast<EnumDefExpr*>(stmt.get())) {
                if (en->bindsVariable && !en->name.lexeme.empty()) {
                    declare(en->name.lexeme, UserSymbol::Namespace, en->name.position, en->name.position + (int)en->name.lexeme.size());
                }
            }
        }
        for (auto& stmt : e->statements) if (stmt) stmt->accept(*this);
        leaveScope();
    }

    void NameResolver::visitAssign(Assign* e) {
        if (e->value) e->value->accept(*this);
        // import 别名：p = import decimal → p 是 decimal 模块的别名
        std::string modName = importModuleName(e->value.get());
        if (!modName.empty()) {
            moduleAliases[e->name.lexeme] = modName;
            declare(e->name.lexeme, UserSymbol::Variable, e->name.position, e->name.position + (int)e->name.lexeme.size());
            return;
        }
        // 如果右侧是 Lambda/Class，已在 hoist 里声明过，这里不重复
        if (dynamic_cast<LambdaExpr*>(e->value.get()) || dynamic_cast<ClassDefExpr*>(e->value.get())) return;
        declare(e->name.lexeme, UserSymbol::Variable, e->name.position, e->name.position + (int)e->name.lexeme.size());
    }

    void NameResolver::visitVariable(Variable* e) {
        record(e, resolveName(e->name.lexeme));
    }

    void NameResolver::visitCall(Call* e) {
        for (auto& arg : e->arguments) if (arg) arg->accept(*this);
        NameRes res = resolveName(e->callee.lexeme);
        res.isCallTarget = true;
        record(e, res);
    }

    void NameResolver::visitDotAccess(DotAccess* e) {
        if (e->object) e->object->accept(*this);
        NameRes res;
        res.isMethod = true;
        res.memberName = e->field.lexeme;
        std::string objName = objectNameOf(e->object.get());
        if (!objName.empty()) {
            std::string actualModule = objName;
            auto aliasIt = moduleAliases.find(objName);
            if (aliasIt != moduleAliases.end()) actualModule = aliasIt->second;
            const BuiltinSymbol* member = index.findModuleMember(actualModule, e->field.lexeme);
            if (member) {
                res.origin = NameRes::Imported;
                res.moduleName = actualModule;
                res.member = member;
                res.isMethod = false;
            } else if (importedModules.count(actualModule)) {
                auto& mm = importedModules[actualModule];
                auto it = mm.find(e->field.lexeme);
                if (it != mm.end()) {
                    res.origin = NameRes::Imported;
                    res.moduleName = actualModule;
                    res.member = &it->second;
                    res.isMethod = false;
                }
            }
        }
        record(e, res);
    }

    void NameResolver::visitMethodCallExpr(MethodCallExpr* e) {
        if (e->object) e->object->accept(*this);
        for (auto& arg : e->arguments) if (arg) arg->accept(*this);
        NameRes res;
        res.isMethod = true;
        res.isCallTarget = true;
        res.memberName = e->method.lexeme;
        std::string objName = objectNameOf(e->object.get());
        if (!objName.empty()) {
            std::string actualModule = objName;
            auto aliasIt = moduleAliases.find(objName);
            if (aliasIt != moduleAliases.end()) actualModule = aliasIt->second;
            const BuiltinSymbol* member = index.findModuleMember(actualModule, e->method.lexeme);
            if (member) {
                res.origin = NameRes::Imported;
                res.moduleName = actualModule;
                res.member = member;
                res.isMethod = false;  // 模块成员，非方法
            } else if (importedModules.count(actualModule)) {
                auto& mm = importedModules[actualModule];
                auto it = mm.find(e->method.lexeme);
                if (it != mm.end()) {
                    res.origin = NameRes::Imported;
                    res.moduleName = actualModule;
                    res.member = &it->second;
                    res.isMethod = false;
                }
            }
        }
        // self.xxx：self 是 SelfExpr（不是 Variable），objectNameOf 返回空，需单独识别为当前类的方法。
        if (res.origin == NameRes::Undefined && e->object && dynamic_cast<SelfExpr*>(e->object.get())) {
            for (Scope* s = current; s; s = s->parent) {
                if (!s->isClass) continue;
                auto it = s->symbols.find(e->method.lexeme);
                if (it != s->symbols.end()) {
                    res.origin = NameRes::User;
                    res.user = &it->second;
                    break;
                }
                // 找不到方法但类有 extends（父类方法，如 engine.GameEngine 的 isKeyDown），
                // 静态无法解析，识别为 User 避免误报 Unknown method。
                if (s->hasSuper) {
                    res.origin = NameRes::User;
                    break;
                }
            }
        }
        if (res.origin == NameRes::Undefined && index.isMethodName(e->method.lexeme)) {
            res.origin = NameRes::Builtin;  // 方法名已知
        }
        record(e, res);
    }

    void NameResolver::visitDotAssign(DotAssign* e) {
        if (e->object) e->object->accept(*this);
        if (e->value) e->value->accept(*this);
    }

    void NameResolver::visitIncludeExpr(IncludeExpr* e) {
    if (e->value) e->value->accept(*this);
}

void NameResolver::visitImportExpr(ImportExpr* e) { handleImport(e); }

    void NameResolver::visitLambdaExpr(LambdaExpr* e) {
        // 匿名 lambda 的内部占位名（"<lambda>"）不对应源码位置，不能 declare：
        // 否则其声明范围 [lpPos, lpPos+8) 会覆盖 '(' 后的参数，导致参数被误判为 Function（黄色）。
        if (!e->name.empty() && e->name[0] != '<') declare(e->name, UserSymbol::Function, e->startPos, e->startPos + (int)e->name.size());
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range, true);
        for (auto& p : e->params) declare(p.lexeme, UserSymbol::Parameter, p.position, p.position + (int)p.lexeme.size());
        for (auto& p : e->kwargParams) declare(p.lexeme, UserSymbol::Parameter, p.position, p.position + (int)p.lexeme.size());
        if (!e->restName.empty()) declare(e->restName, UserSymbol::Parameter, e->startPos, e->startPos);
        if (e->body) e->body->accept(*this);
        leaveScope();
    }

    void NameResolver::visitClassDefExpr(ClassDefExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range, false, false, true);
        current->hasSuper = (e->superClassExpr != nullptr);
        for (auto& t : e->traitExprs) { if (t) t->accept(*this); }
        // 先 declare 所有属性（含方法），再 visit 值：方法体里的 self.xxx 需要能先看到同类的其它方法，
        // 否则 self.generateLevel / self.tryMove / self.drawCentered 会被误报 Unknown method。
        for (auto& p : e->staticProperties) {
            declare(p.name.lexeme, UserSymbol::Property, p.name.position, p.name.position + (int)p.name.lexeme.size());
        }
        for (auto& p : e->instanceProperties) {
            declare(p.name.lexeme, UserSymbol::Property, p.name.position, p.name.position + (int)p.name.lexeme.size());
        }
        for (auto& p : e->staticProperties) {
            if (p.value) p.value->accept(*this);
        }
        for (auto& p : e->instanceProperties) {
            if (p.value) p.value->accept(*this);
        }
        leaveScope();
    }

    void NameResolver::visitNamespaceDecl(NamespaceDecl* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range, false, true);
        if (e->body) e->body->accept(*this);
        leaveScope();
    }

    void NameResolver::visitEnumDefExpr(EnumDefExpr* e) {
        for (auto& m : e->members) {
            if (m.second) m.second->accept(*this);
        }
    }

    // ---------- 简单遍历 ----------
    void NameResolver::visitBinary(Binary* e) {
        if (e->left) e->left->accept(*this);
        if (e->right) e->right->accept(*this);
    }
    void NameResolver::visitUnary(Unary* e) {
        if (e->right) e->right->accept(*this);
    }
    void NameResolver::visitMatrixNode(MatrixNode* e) {
        for (auto& row : e->elements) for (auto& c : row) if (c) c->accept(*this);
    }
    void NameResolver::visitListNode(ListNode* e) {
        for (auto& row : e->elements) for (auto& c : row) if (c) c->accept(*this);
    }
    void NameResolver::visitIfExpr(IfExpr* e) {
        if (e->condition) e->condition->accept(*this);
        if (e->thenBranch) e->thenBranch->accept(*this);
        if (e->elseBranch) e->elseBranch->accept(*this);
    }
    void NameResolver::visitWhileExpr(WhileExpr* e) {
        if (e->condition) e->condition->accept(*this);
        if (e->body) e->body->accept(*this);
    }
    void NameResolver::visitForExpr(ForExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        if (e->initializer) e->initializer->accept(*this);
        if (e->condition) e->condition->accept(*this);
        if (e->update) e->update->accept(*this);
        if (e->body) e->body->accept(*this);
        leaveScope();
    }
    void NameResolver::visitYieldExpr(YieldExpr* e) { if (e->value) resolve(e->value.get()); }
    void NameResolver::visitSpawnExpr(SpawnExpr* e) { resolve(e->body.get()); }
    void NameResolver::visitReturnExpr(ReturnExpr* e) {
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitIndexAccess(IndexAccess* e) {
        if (e->object) e->object->accept(*this);
        for (auto& idx : e->indices) if (idx) idx->accept(*this);
    }
    void NameResolver::visitIndexAssign(IndexAssign* e) {
        if (e->objectExpr) e->objectExpr->accept(*this);
        for (auto& chain : e->indexChain) for (auto& idx : chain) if (idx) idx->accept(*this);
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitLocalDecl(LocalDecl* e) {
        declare(e->name.lexeme, UserSymbol::Variable, e->name.position, e->name.position + (int)e->name.lexeme.size());
    }
    void NameResolver::visitRefDecl(RefDecl* e) {
        declare(e->name.lexeme, UserSymbol::Variable, e->name.position, e->name.position + (int)e->name.lexeme.size());
    }
    void NameResolver::visitStateDecl(StateDecl* e) {
        declare(e->name.lexeme, UserSymbol::Variable, e->name.position, e->name.position + (int)e->name.lexeme.size());
    }
    void NameResolver::visitConstDecl(ConstDecl* e) {
        declare(e->name.lexeme, UserSymbol::Variable, e->name.position, e->name.position + (int)e->name.lexeme.size());
    }
    void NameResolver::visitCompoundAssign(CompoundAssign* e) {
        if (e->target) e->target->accept(*this);
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitInvokeExpr(InvokeExpr* e) {
        if (e->callee) e->callee->accept(*this);
        for (auto& arg : e->arguments) if (arg) arg->accept(*this);
    }
    void NameResolver::visitForInExpr(ForInExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        if (e->iterable) e->iterable->accept(*this);
        if (e->body) e->body->accept(*this);
        leaveScope();
    }
    void NameResolver::visitThrowExpr(ThrowExpr* e) {
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitTryCatchExpr(TryCatchExpr* e) {
        if (e->tryBody) e->tryBody->accept(*this);
        for (auto& b : e->catchBranches) {
            if (b.guard) b.guard->accept(*this);
            if (b.body) b.body->accept(*this);
        }
    }
    void NameResolver::visitDestructAssign(DestructAssign* e) {
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitFStringExpr(FStringExpr* e) {
        for (auto& x : e->exprs) if (x) x->accept(*this);
    }
    void NameResolver::visitMatrixCompExpr(MatrixCompExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        for (auto& c : e->clauses) {
            if (c.iterable) c.iterable->accept(*this);
            for (auto& cond : c.conditions) if (cond) cond->accept(*this);
        }
        if (e->valueExpr) e->valueExpr->accept(*this);
        leaveScope();
    }
    void NameResolver::visitListCompExpr(ListCompExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        for (auto& c : e->clauses) {
            if (c.iterable) c.iterable->accept(*this);
            for (auto& cond : c.conditions) if (cond) cond->accept(*this);
        }
        if (e->valueExpr) e->valueExpr->accept(*this);
        leaveScope();
    }
    void NameResolver::visitSetCompExpr(SetCompExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        for (auto& c : e->clauses) {
            if (c.iterable) c.iterable->accept(*this);
            for (auto& cond : c.conditions) if (cond) cond->accept(*this);
        }
        if (e->valueExpr) e->valueExpr->accept(*this);
        leaveScope();
    }
    void NameResolver::visitDictCompExpr(DictCompExpr* e) {
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range);
        for (auto& c : e->clauses) {
            if (c.iterable) c.iterable->accept(*this);
            for (auto& cond : c.conditions) if (cond) cond->accept(*this);
        }
        if (e->keyExpr) e->keyExpr->accept(*this);
        if (e->valueExpr) e->valueExpr->accept(*this);
        leaveScope();
    }
    void NameResolver::visitDictLiteral(DictLiteral* e) {
        for (auto& p : e->entries) {
            if (p.first) p.first->accept(*this);
            if (p.second) p.second->accept(*this);
        }
    }
    void NameResolver::visitSetLiteral(SetLiteral* e) {
        for (auto& x : e->elements) if (x) x->accept(*this);
    }
    void NameResolver::visitSliceExpr(SliceExpr* e) {
        if (e->start) e->start->accept(*this);
        if (e->end) e->end->accept(*this);
        if (e->step) e->step->accept(*this);
    }
    void NameResolver::visitSequenceExpr(SequenceExpr* e) {
        for (auto& x : e->expressions) if (x) x->accept(*this);
    }
    // 收集 match 模式里绑定的变量（含嵌套模式），它们只在该分支的 guard/body 内可见
    static void collectPatternBindings(const Pattern* p, std::vector<std::pair<Token, std::string>>& out) {
        if (!p) return;
        if (auto* vp = dynamic_cast<const VariablePattern*>(p)) {
            std::string hint;
            if (vp->typeHint) {
                if (auto* v = dynamic_cast<const Variable*>(vp->typeHint.get())) hint = v->name.lexeme;
            }
            out.push_back({vp->name, hint});
        } else if (auto* rp = dynamic_cast<const RestPattern*>(p)) {
            std::string hint;
            if (rp->typeHint) {
                if (auto* v = dynamic_cast<const Variable*>(rp->typeHint.get())) hint = v->name.lexeme;
            }
            out.push_back({rp->name, hint});
        } else if (auto* lp = dynamic_cast<const ListPattern*>(p)) {
            for (const auto& el : lp->elements) collectPatternBindings(el.get(), out);
            if (lp->rest) collectPatternBindings(lp->rest.get(), out);
        } else if (auto* mp = dynamic_cast<const MatrixPattern*>(p)) {
            for (const auto& row : mp->rows)
                for (const auto& el : row) collectPatternBindings(el.get(), out);
            if (mp->restRow) collectPatternBindings(mp->restRow.get(), out);
        } else if (auto* dp = dynamic_cast<const DictPattern*>(p)) {
            for (const auto& [key, el] : dp->entries) collectPatternBindings(el.get(), out);
            if (dp->rest) collectPatternBindings(dp->rest.get(), out);
        } else if (auto* defp = dynamic_cast<const DefaultPattern*>(p)) {
            collectPatternBindings(defp->inner.get(), out);
        }
    }

    void NameResolver::visitMatchExpr(MatchExpr* e) {
        if (e->subject) e->subject->accept(*this);
        for (auto& b : e->branches) {
            Range range;
            int startPos = b.patterns.empty() ? e->startPos : b.patterns.front()->startPos;
            int endPos = b.body ? b.body->endPos : e->endPos;
            range.start = doc->offsetToPosition(startPos);
            range.end = doc->offsetToPosition(endPos);
            enterScope(current, range, true);
            std::vector<std::pair<Token, std::string>> bindings;
            for (const auto& pattern : b.patterns) collectPatternBindings(pattern.get(), bindings);
            for (const auto& [tok, hint] : bindings) {
                declare(tok.lexeme, UserSymbol::Variable, tok.position, tok.position + static_cast<int>(tok.lexeme.size()), hint);
            }
            if (b.guard) b.guard->accept(*this);
            if (b.body) b.body->accept(*this);
            leaveScope();
        }
    }
    void NameResolver::visitGroupingExpr(GroupingExpr* e) {
        if (e->expression) e->expression->accept(*this);
    }
    void NameResolver::visitMacroDefExpr(MacroDefExpr* e) {
        declare(e->name.lexeme, UserSymbol::Function, e->name.position, e->name.position + (int)e->name.lexeme.size());
        Range range;
        range.start = doc->offsetToPosition(e->startPos);
        range.end = doc->offsetToPosition(e->endPos);
        enterScope(current, range, true);
        for (auto& p : e->params) declare(p.lexeme, UserSymbol::Parameter, p.position, p.position + (int)p.lexeme.size());
        if (e->body) e->body->accept(*this);
        leaveScope();
    }
    void NameResolver::visitMacroCallExpr(MacroCallExpr* e) {
        for (auto& arg : e->arguments) if (arg) arg->accept(*this);
        NameRes res = resolveName(e->macroName.lexeme);
        record(e, res);
        // 宏名位置 → 解析结果（hover 用，整名范围匹配）
        declaredAt[e->macroName.position] = res;
    }
    void NameResolver::visitQuoteExpr(QuoteExpr* e) {
        if (e->body) e->body->accept(*this);
    }
    void NameResolver::visitUnquoteExpr(UnquoteExpr* e) {
        if (e->expr) e->expr->accept(*this);
    }
    void NameResolver::visitExprAssign(ExprAssign* e) {
        if (e->target) e->target->accept(*this);
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitDeferExpr(DeferExpr* e) {
        if (e->body) e->body->accept(*this);
    }
    void NameResolver::visitKeywordArgExpr(KeywordArgExpr* e) {
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitSpreadExpr(SpreadExpr* e) {
        if (e->value) e->value->accept(*this);
    }
    void NameResolver::visitTypeAssertExpr(TypeAssertExpr* e) {
        if (e->value) e->value->accept(*this);
        if (e->typeHint) e->typeHint->accept(*this);
    }

} // namespace lsp
} // namespace jc
