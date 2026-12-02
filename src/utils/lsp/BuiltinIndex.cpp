#include "BuiltinIndex.h"
#include "../../vm/VM.h"
#include "../../vm/HelpRouter.h"
#include "../../memory/Value.h"
#include "../../utils/json/Json.h"

namespace jc {
namespace lsp {

    // ---------- 文档读取辅助 ----------
    static std::string docStr(const Json& entry, const char* key) {
        if (!entry.isObject() || !entry.has(key)) return "";
        const Json& v = entry[key];
        if (v.isString()) return v.strVal;
        if (v.isArray() && !v.arrVal.empty() && v.arrVal[0].isString()) return v.arrVal[0].strVal;
        return "";
    }

    static std::vector<std::string> docExamples(const Json& entry) {
        std::vector<std::string> examples;
        if (!entry.isObject() || !entry.has("examples") || !entry["examples"].isArray()) return examples;
        for (const auto& e : entry["examples"].arrVal) {
            if (e.isString()) examples.push_back(e.strVal);
        }
        return examples;
    }

    static std::vector<std::string> docAliases(const Json& entry) {
        std::vector<std::string> aliases;
        if (!entry.isObject() || !entry.has("aliases") || !entry["aliases"].isArray()) return aliases;
        for (const auto& a : entry["aliases"].arrVal) {
            if (a.isString()) aliases.push_back(a.strVal);
        }
        return aliases;
    }

    // 类型名 → 返回类型签名（类型构造函数的返回类型）
    static TypeSig typeSigFromName(const std::string& name) {
        if (name == "int") return TypeSig::bt(BuiltinType::INT);
        if (name == "float") return TypeSig::bt(BuiltinType::FLOAT);
        if (name == "string") return TypeSig::bt(BuiltinType::STRING);
        if (name == "bool") return TypeSig::bt(BuiltinType::BOOL);
        if (name == "none_type") return TypeSig::bt(BuiltinType::NONE_TYPE);
        if (name == "list") return TypeSig::bt(BuiltinType::LIST);
        if (name == "dict") return TypeSig::bt(BuiltinType::DICT);
        if (name == "set") return TypeSig::bt(BuiltinType::SET);
        if (name == "fraction") return TypeSig::bt(BuiltinType::FRACTION);
        if (name == "complex") return TypeSig::bt(BuiltinType::COMPLEX);
        if (name == "symbolic") return TypeSig::bt(BuiltinType::SYMBOLIC);
        if (name == "matrix") { TypeSig s; s.types = { BuiltinType::REALMAT, BuiltinType::COMPLEXMAT, BuiltinType::SYMMAT }; return s; }
        if (name == "realmatrix") return TypeSig::bt(BuiltinType::REALMAT);
        if (name == "complexmatrix") return TypeSig::bt(BuiltinType::COMPLEXMAT);
        if (name == "symmatrix") return TypeSig::bt(BuiltinType::SYMMAT);
        if (name == "function") return TypeSig::bt(BuiltinType::FUNC);
        if (name == "class_type") return TypeSig::bt(BuiltinType::CLASS);
        if (name == "instance") return TypeSig::bt(BuiltinType::INSTANCE);
        if (name == "namespace_type") return TypeSig::bt(BuiltinType::NAMESPACE);
        if (name == "type") return TypeSig::bt(BuiltinType::TYPE_DEF);
        if (name == "slice") return TypeSig::bt(BuiltinType::SLICE);
        if (name == "task") return TypeSig::bt(BuiltinType::TASK);
        if (name == "any") return TypeSig::bt(BuiltinType::ANY);
        return TypeSig();
    }

    BuiltinIndex::BuiltinIndex() {
        buildGlobals();
        buildModules();
        buildMethods();
        buildClassMethods();
        buildTypes();
        buildKeywords();
    }

    void BuiltinIndex::buildGlobals() {
        HelpRouter::init();
        const Json& helpAst = HelpRouter::helpAst;
        const Json* funcsNode = nullptr;
        if (helpAst.isObject() && helpAst.has("global_functions")) funcsNode = &helpAst["global_functions"];

        if (!VM::activeVM) return;
        const auto& paramNames = VM::activeVM->getBuiltinParamNames();
        const auto& defaultCounts = VM::activeVM->getBuiltinDefaultCount();
        const auto& restNames = VM::activeVM->getBuiltinRestName();
        const auto& kwargNames = VM::activeVM->getBuiltinKwargNames();
        const auto& kwargsNames = VM::activeVM->getBuiltinKwargsName();
        const auto& kwargDefaults = VM::activeVM->getBuiltinKwargDefaultCount();
        const auto& paramTypesMap = VM::activeVM->getBuiltinParamTypes();
        const auto& returnTypeMap = VM::activeVM->getBuiltinReturnType();

        for (const auto& [name, pnames] : paramNames) {
            BuiltinSymbol sym;
            sym.name = name;
            sym.kind = BuiltinKind::Function;
            sym.paramNames = pnames;
            int def = 0;
            auto itDefault = defaultCounts.find(name);
            if (itDefault != defaultCounts.end()) def = itDefault->second;
            sym.hasArity = true;
            sym.maxArgs = static_cast<int>(pnames.size());
            sym.minArgs = sym.maxArgs - def;
            auto itR = restNames.find(name);
            if (itR != restNames.end()) sym.restName = itR->second;
            if (!sym.restName.empty()) sym.maxArgs = -1;
            auto itK = kwargNames.find(name);
            if (itK != kwargNames.end()) sym.kwargNames = itK->second;
            auto itKs = kwargsNames.find(name);
            if (itKs != kwargsNames.end()) sym.kwargsName = itKs->second;
            auto itD = kwargDefaults.find(name);
            if (itD != kwargDefaults.end()) sym.kwargDefaultCount = itD->second;
            auto itPT = paramTypesMap.find(name);
            if (itPT != paramTypesMap.end()) sym.paramTypes = itPT->second;
            auto itRT = returnTypeMap.find(name);
            if (itRT != returnTypeMap.end()) sym.returnType = itRT->second;

            if (funcsNode && funcsNode->isObject() && funcsNode->has(name)) {
                const Json& e = (*funcsNode)[name];
                sym.signatureText = docStr(e, "signature");
                sym.desc = docStr(e, "desc");
                sym.examples = docExamples(e);
                for (auto& alias : docAliases(e)) {
                    BuiltinSymbol aliasSym = sym;
                    aliasSym.name = alias;
                    globals[alias] = std::move(aliasSym);
                }
            }
            globals[name] = std::move(sym);
        }
    }

    void BuiltinIndex::buildModules() {
        HelpRouter::init();
        const Json& helpAst = HelpRouter::helpAst;

        // 模块名 → documentation.json 分类
        static const std::unordered_map<std::string, std::string> modToCat = {
            {"sys", "sys_methods"}, {"math", "math_methods"},
            {"cas", "cas_methods"}, {"random", "random_methods"}
        };

        if (!VM::activeVM) return;
        const auto& modules = VM::activeVM->getBuiltinModules();

        auto readDoc = [&](const std::string& mod, const std::string& fnName) -> std::pair<std::string, std::string> {
            auto itC = modToCat.find(mod);
            if (itC == modToCat.end()) return {};
            if (!helpAst.isObject() || !helpAst.has(itC->second)) return {};
            const Json& cat = helpAst[itC->second];
            if (!cat.isObject() || !cat.has(fnName)) return {};
            const Json& e = cat[fnName];
            return { docStr(e, "signature"), docStr(e, "desc") };
        };

        for (const auto& [modName, modVal] : modules) {
            if (!modVal.isObjType(ObjType::NAMESPACE)) continue;
            auto* ns = static_cast<ObjNamespace*>(modVal.asObj());
            for (const auto& [fnName, field] : ns->fields) {
                if (!field.upval) continue;
                Value fnVal = field.upval->closed;
                if (!fnVal.isFunctionClosure()) continue;
                auto* cl = fnVal.asFunction();

                BuiltinSymbol sym;
                sym.name = fnName;
                sym.kind = BuiltinKind::ModuleMember;
                sym.owner = modName;
                sym.hasArity = true;
                sym.minArgs = cl->minArgs();
                sym.maxArgs = cl->restName.empty() ? cl->maxArgs() : -1;
                sym.paramNames = cl->paramNames;
                if (!cl->restName.empty()) sym.restName = cl->restName;
                sym.kwargNames = cl->kwargNames;
                sym.kwargsName = cl->kwargsName;

                auto [sig, desc] = readDoc(modName, fnName);
                sym.signatureText = sig;
                sym.desc = desc;

                moduleMembers[modName][fnName] = std::move(sym);
            }
        }
    }

    void BuiltinIndex::buildMethods() {
        HelpRouter::init();
        const Json& helpAst = HelpRouter::helpAst;

        static const std::unordered_map<std::string, std::string> typeToCat = {
            {"matrix", "matrix_methods"}, {"list", "list_methods"},
            {"string", "string_methods"}, {"dict", "dict_methods"}, {"set", "set_methods"},
            {"instance", "instance_methods"}, {"class", "class_methods"},
            {"namespace", "namespace_methods"}, {"task", "task_methods"}
        };

        for (const auto& [typeName, catName] : typeToCat) {
            if (!helpAst.isObject() || !helpAst.has(catName)) continue;
            const Json& cat = helpAst[catName];
            if (!cat.isObject()) continue;
            for (const auto& [methodName, entry] : cat.objVal) {
                if (!entry.isObject()) continue;
                BuiltinSymbol sym;
                sym.name = methodName;
                sym.kind = BuiltinKind::Method;
                sym.owner = typeName;
                sym.signatureText = docStr(entry, "signature");
                sym.desc = docStr(entry, "desc");
                sym.examples = docExamples(entry);
                methodNameSet.insert(methodName);
                methods[typeName][methodName] = sym;
                for (auto& alias : docAliases(entry)) {
                    methodNameSet.insert(alias);
                    BuiltinSymbol aliasSym = sym;
                    aliasSym.name = alias;
                    methods[typeName][alias] = std::move(aliasSym);
                }
            }
        }
    }

    void BuiltinIndex::buildClassMethods() {
        HelpRouter::init();
        const Json& helpAst = HelpRouter::helpAst;
        if (!helpAst.isObject()) return;

        static const std::vector<std::string> categories = {
            "matrix_methods", "list_methods", "string_methods", "dict_methods", "set_methods",
            "instance_methods", "class_methods", "namespace_methods",
            "sys_methods", "math_methods", "cas_methods", "random_methods"
        };
        for (const auto& catName : categories) {
            if (!helpAst.has(catName)) continue;
            const Json& cat = helpAst[catName];
            if (!cat.isObject()) continue;
            for (const auto& [key, entry] : cat.objVal) {
                size_t dot = key.find('.');
                if (dot == std::string::npos || dot == 0 || dot + 1 >= key.size()) continue;
                if (!entry.isObject()) continue;
                std::string owner = key.substr(0, dot);
                std::string name = key.substr(dot + 1);
                BuiltinSymbol sym;
                sym.name = name;
                sym.kind = BuiltinKind::Method;
                sym.owner = owner;
                sym.signatureText = docStr(entry, "signature");
                sym.desc = docStr(entry, "desc");
                sym.examples = docExamples(entry);
                methodNameSet.insert(name);
                classMethods[owner][name] = std::move(sym);
            }
        }
    }

    void BuiltinIndex::buildTypes() {
        // Value.h BuiltinType 枚举名 + complex（去 bigint）。表面名与内部名一并纳入。
        static const std::vector<std::string> names = {
            "any", "int", "float", "string", "bool", "none_type", "list", "dict", "set",
            "fraction", "symbolic", "realmatrix", "complexmatrix", "symmatrix", "function",
            "class_type", "instance", "namespace_type", "custom_class", "type", "slice",
            "complex", "matrix", "task"
        };
        for (const auto& n : names) {
            typeNameSet.insert(n);
            BuiltinSymbol sym;
            sym.name = n;
            sym.kind = BuiltinKind::Type;
            sym.returnType = typeSigFromName(n);  // 类型构造函数的返回类型
            globals[n] = std::move(sym);
        }
        // PredefinedClasses 里 registerBuiltinValue 注册的自定义类（callable 类构造器），
        // 不在 BuiltinType 枚举里，单独注册避免 range(...) / Exception(...) 被误报 Undefined function。
        static const std::vector<std::string> extraClasses = {
            "range", "Exception", "BaseNum", "ASTNode", "Token", "TokenStream"
        };
        for (const auto& n : extraClasses) {
            BuiltinSymbol sym;
            sym.name = n;
            sym.kind = BuiltinKind::Class;
            globals[n] = std::move(sym);
        }
    }

    void BuiltinIndex::buildKeywords() {
        HelpRouter::init();
        const Json& helpAst = HelpRouter::helpAst;
        if (helpAst.isObject() && helpAst.has("keywords") && helpAst["keywords"].isObject()) {
            for (const auto& [kw, v] : helpAst["keywords"].objVal) {
                keywordSet.insert(kw);
            }
        }
    }

    const BuiltinSymbol* BuiltinIndex::findGlobal(const std::string& name) const {
        auto it = globals.find(name);
        return it != globals.end() ? &it->second : nullptr;
    }

    const BuiltinSymbol* BuiltinIndex::findModuleMember(const std::string& module, const std::string& name) const {
        auto itM = moduleMembers.find(module);
        if (itM == moduleMembers.end()) return nullptr;
        auto it = itM->second.find(name);
        return it != itM->second.end() ? &it->second : nullptr;
    }

    const BuiltinSymbol* BuiltinIndex::findMethod(const std::string& typeName, const std::string& method) const {
        auto itT = methods.find(typeName);
        if (itT == methods.end()) return nullptr;
        auto it = itT->second.find(method);
        return it != itT->second.end() ? &it->second : nullptr;
    }

    const BuiltinSymbol* BuiltinIndex::findClassMethod(const std::string& owner, const std::string& method) const {
        auto itC = classMethods.find(owner);
        if (itC == classMethods.end()) return nullptr;
        auto it = itC->second.find(method);
        return it != itC->second.end() ? &it->second : nullptr;
    }

    bool BuiltinIndex::hasClassMethods(const std::string& owner) const {
        return classMethods.count(owner) > 0;
    }

    const std::unordered_map<std::string, BuiltinSymbol>& BuiltinIndex::classMethodsOf(const std::string& owner) const {
        static const std::unordered_map<std::string, BuiltinSymbol> empty;
        auto it = classMethods.find(owner);
        return it == classMethods.end() ? empty : it->second;
    }

    bool BuiltinIndex::isKeyword(const std::string& name) const {
        return keywordSet.count(name) > 0;
    }

    bool BuiltinIndex::isTypeName(const std::string& name) const {
        return typeNameSet.count(name) > 0;
    }

    bool BuiltinIndex::isMethodName(const std::string& name) const {
        return methodNameSet.count(name) > 0;
    }

} // namespace lsp
} // namespace jc
