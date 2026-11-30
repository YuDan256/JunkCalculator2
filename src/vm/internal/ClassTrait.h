#ifndef JC2_VM_INTERNAL_CLASS_TRAIT_H
#define JC2_VM_INTERNAL_CLASS_TRAIT_H

#include "vm/VM.h"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace jc {

// trait 签名校验：抽象方法 vs 实现方法（参数名/rest/kwarg/参数类型/返回类型 全相等）

inline bool traitSignatureMatches(const ObjClosure* a, const ObjClosure* b) {
    if (!a || !b) return false;
    if (a->paramNames != b->paramNames) return false;
    if (a->restName != b->restName) return false;
    if (a->kwargNames != b->kwargNames) return false;
    if (a->kwargsName != b->kwargsName) return false;
    if (a->paramTypesCount != b->paramTypesCount) return false;
    for (int i = 0; i < a->paramTypesCount; ++i) {
        if (a->paramTypes[i].as_bits != b->paramTypes[i].as_bits) return false;
    }
    if (a->returnType.as_bits != b->returnType.as_bits) return false;
    return true;
}

// ★ 覆盖 trait 默认方法时的签名校验（子类路径）。
//   默认方法在 trait 里的签名和抽象方法一样是对外契约，覆盖必须一致；原先只有抽象
//   方法走校验，于是 trait 的默认方法被覆盖后"随便写都行"（改参数个数/参数名/返回
//   类型全部静默通过）。
//   直接组合（`class C with I { f() = ... }`）由 applyTrait 负责；这里管的是
//   `class B extends A { f() = ... }` 且 A 的 f 来自 trait —— 编译顺序是
//   「继承 → 定义自身成员 → with trait」，定义自身成员那一刻类还没有 traits，
//   但父类已经有了，所以顺着父类链就能找到那份契约。
//   判据是"被覆盖的方法其 owner_class 是个 trait"：applyTrait 复制 trait 成员时会
//   把 owner_class 指向该 trait，而普通继承的方法 owner_class 是定义它的类，
//   因此后者仍然可以自由覆盖。
inline void checkTraitDefaultOverride(ObjClass* cls, const std::string& name, ObjClosure* newFn) {
    if (!cls || !newFn) return;
    for (ObjClass* p = cls->parent; p; p = p->parent) {
        const PropertyDescriptor* pit = p->findMember(name);
        if (!pit) continue;
        if (!pit->val.isFunctionClosure()) return;
        ObjClosure* inherited = pit->val.asFunction();
        ObjClass* owner = inherited ? inherited->owner_class : nullptr;
        if (!owner || !owner->isTrait) return;
        const PropertyDescriptor* tit = owner->findMember(name);
        if (!tit) return;
        auto* dfn = tit->val.isFunctionClosure() ? tit->val.asFunction() : nullptr;
        if (!traitSignatureMatches(dfn, newFn)) {
            JC2_THROW(TypeError, "Method '" + name + "' overrides default method of trait '"
                + owner->name + "' with an incompatible signature.");
        }
        return;
    }
}

// 递归平铺 trait：祖先在前，自身在后；返回「祖先在前、自身在后」且已去重的顺序表
inline void flattenTrait(ObjClass* tr, std::vector<ObjClass*>& out) {
    if (!tr) return;
    if (std::find(out.begin(), out.end(), tr) != out.end()) return;
    for (auto* ancestor : tr->traits) {
        flattenTrait(ancestor, out);
    }
    out.push_back(tr);
}

// 收集 tr 及全部祖先 trait 的抽象方法（去重）。若某个名字在更派生的 trait 里已被具体实现
// 覆盖，则它不再是待实现的契约（`trait B with I { run(x) = ... }` 即满足了 I 的 run）。
inline void collectAbstractMethods(ObjClass* tr, std::vector<std::pair<std::string, PropertyDescriptor>>& out) {
    std::vector<ObjClass*> chain;
    flattenTrait(tr, chain);
    std::unordered_set<std::string> satisfied;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {   // 派生 → 祖先
        for (auto& [name, pd] : (*it)->members) {
            if (!pd.is_abstract) satisfied.insert(name);
        }
        for (auto& [name, pd] : (*it)->properties) {
            if (!pd.is_abstract) satisfied.insert(name);
        }
    }
    std::unordered_set<std::string> seen;
    for (auto* t : chain) {
        if (!t) continue;
        for (auto& [name, pd] : t->members) {
            if (!pd.is_abstract || satisfied.count(name)) continue;
            if (seen.insert(name).second) out.emplace_back(name, pd);
        }
        for (auto& [name, pd] : t->properties) {
            if (!pd.is_abstract || satisfied.count(name)) continue;
            if (seen.insert(name).second) out.emplace_back(name, pd);
        }
    }
}

// 派生 → 祖先：对每个成员名，找出最靠前的来源（更派生的 trait 覆盖其祖先 trait）
inline void computeShadowed(const std::vector<ObjClass*>& chain, std::unordered_map<std::string, ObjClass*>& firstBy) {
    firstBy.clear();
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {   // 派生 → 祖先
        for (auto& [name, pd] : (*it)->members) {
            (void)pd;
            firstBy.emplace(name, *it);   // 先写入者即最派生来源
        }
        for (auto& [name, pd] : (*it)->properties) {
            (void)pd;
            firstBy.emplace(name, *it);   // 先写入者即最派生来源
        }
    }
}

// 应用 trait：
//   ① 复制阶段——按「后列出的 trait 覆盖先列出的」逆序处理各个待组合 trait；单个 trait
//      内部按其自身平铺链的「派生覆盖祖先」顺序合并（合并表 base 只保留有效项，被派生
//      trait 遮蔽的祖先同名成员不再重复写入），再落进类的成员表；
//   ② 校验阶段——复制全部完成后才校验抽象方法，实现来源为：类自身成员 → 已合并的
//      默认实现 → 父类链。这样 `trait B with I` 中 I 的抽象方法既能由类实现，也能由
//      B 的默认实现满足，而不会误报 "does not implement abstract method"。
inline void applyTrait(ObjClass* cls, ObjClass* tr, std::unordered_set<std::string>& ownMembers) {
    std::vector<ObjClass*> chain;
    flattenTrait(tr, chain);
    if (chain.empty()) return;

    // ★ 先备份类自身成员：trait 只能填补类未提供的名字，绝不能覆盖类自身定义
    std::vector<std::pair<std::string, PropertyDescriptor>> ownBackup;
    for (auto& name : ownMembers) {
        auto mit = cls->members.find(name);
        if (mit != cls->members.end()) { ownBackup.emplace_back(name, mit->second); continue; }
        auto it = cls->properties.find(name);
        if (it != cls->properties.end()) ownBackup.emplace_back(name, it->second);
    }

    // ★ 平铺 traits 表（祖先在前、自身在后；已存在的不重复添加）
    for (auto* t : chain) {
        if (std::find(cls->traits.begin(), cls->traits.end(), t) == cls->traits.end()) {
            cls->traits.push_back(t);
        }
    }

    // ★ 复制阶段：单个 trait 内部派生覆盖祖先，合并成有序 base 后写入类成员表
    std::unordered_map<std::string, PropertyDescriptor> base;
    std::vector<std::string> baseOrder;
    std::unordered_map<std::string, ObjClass*> firstBy;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {   // 祖先 → 派生
        ObjClass* t = *it;
        computeShadowed(chain, firstBy);
        for (auto& [name, pd] : t->members) {
            if (ownMembers.count(name)) continue;               // 类自身成员优先
            auto f = firstBy.find(name);
            if (f != firstBy.end() && f->second != t) continue; // 已被更派生的 trait 覆盖
            auto ins = base.emplace(name, pd);
            if (ins.second) baseOrder.push_back(name);
            else ins.first->second = pd;                        // 更派生者后写入 → 生效
        }
        for (auto& [name, pd] : t->properties) {
            if (ownMembers.count(name)) continue;               // 类自身成员优先
            auto f = firstBy.find(name);
            if (f != firstBy.end() && f->second != t) continue; // 已被更派生的 trait 覆盖
            auto ins = base.emplace(name, pd);
            if (ins.second) baseOrder.push_back(name);
            else ins.first->second = pd;                        // 更派生者后写入 → 生效
        }
    }
    // trait 成员按域复制进宿主：static 与字段声明进 static 域，其余是实例成员模板（§2.6）
    for (auto& name : baseOrder) {
        const PropertyDescriptor& pd = base[name];
        if (pd.is_static || pd.is_field_decl) cls->properties[name] = pd;
        else cls->members[name] = pd;
    }

    // ★ 生命周期钩子的平铺规则：init / finalize 作为默认实现传给宿主（宿主自己定义了就不覆盖），
    //   字段初始化器**不平铺**——它按声明类执行，宿主构造时会单独遍历 traits 跑各自那份，
    //   平铺过来会导致同一个初始化器执行两次。
    if (tr->hasInit() && !cls->hasInit()) cls->initFn = tr->initFn;
    if (tr->hasFinalize() && !cls->hasFinalize()) cls->finalizeFn = tr->finalizeFn;

    // ★ 记录 trait 方法的词法归属：非 local 方法的闭包在 METHOD 定义时不会写 owner_class，
    // 而经 trait 复制进类的方法需要知道「自己来自哪个 trait」，否则 trait 的 local 成员
    // 无法按词法作用域解析（owner_class 只在定义时设置一次，故只补 nullptr 的情形）。
    for (auto& name : baseOrder) {
        const PropertyDescriptor* pd = cls->ownMember(name);
        if (!pd) continue;
        Value& v = const_cast<Value&>(pd->val);
        if (v.isFunctionClosure()) {
            ObjClosure* fn = v.asFunction();
            if (fn && !fn->owner_class) fn->owner_class = tr;
        }
    }

    // ★ 还原类自身成员，确保 trait 永远不能覆盖类自身的定义
    for (auto& [name, pd] : ownBackup) {
        if (cls->members.count(name)) cls->members[name] = pd;
        else cls->properties[name] = pd;
    }

    // ★ 覆盖默认方法同样要校验签名。
    //   原先只有抽象方法走签名校验，于是 trait 里的默认方法一旦被覆盖就成了
    //   "随便写都行"：`trait I { run(x, y) -> int = x + y }` 之下
    //   `class C with I { run(x) -> int = x }`（少一个参数）、
    //   `{ run(a, b) -> int = a }`（改参数名）、
    //   `{ run(x, y) -> string = "" }`（改返回类型）全部静默通过 ——
    //   而默认方法在 trait 里的签名和抽象方法一样是对外的契约，覆盖必须一致。
    //   注意要遍历 trait 链本身：类自己定义过的名字在上面合并时被 `ownMembers`
    //   跳过了，根本不会进 baseOrder。
    //   放在 ownBackup 还原之后、`isTrait` 提前返回之前：trait 组合 trait 时
    //   派生 trait 覆盖祖先默认方法也应受同一约束。
    {
        std::unordered_set<std::string> seenDecl;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {   // 派生 → 祖先
            ObjClass* t = *it;
            for (auto& [name, pd] : t->members) {
                if (!cls->ownMembers.count(name)) continue;          // 只有自己定义的才算覆盖
                if (!seenDecl.insert(name).second) continue;         // 更派生的声明已生效
                if (pd.is_abstract) continue;                        // 抽象方法走下面的"未实现"校验
                if (!pd.val.isFunctionClosure()) continue;           // 字段/常量不走方法签名
                const PropertyDescriptor* pit = cls->ownMember(name);
                if (!pit) continue;
                auto* dfn = pd.val.asFunction();
                auto* ofn = pit->val.isFunctionClosure() ? pit->val.asFunction() : nullptr;
                if (!traitSignatureMatches(dfn, ofn)) {
                    JC2_THROW(TypeError, "Method '" + name + "' overrides default method of trait '"
                        + t->name + "' with an incompatible signature.");
                }
            }
        }
    }

    // ★ 目标本身是 trait（trait 组合 trait）：抽象方法无需在此实现，继续向下传递，
    // 等真正 with 它的类来满足。
    if (cls->isTrait) return;

    // ★ 校验阶段：抽象方法必须已被实现，且签名严格相等
    std::vector<std::pair<std::string, PropertyDescriptor>> abstracts;
    collectAbstractMethods(tr, abstracts);
    for (auto& [name, pd] : abstracts) {
        const PropertyDescriptor* impl = nullptr;
        const PropertyDescriptor* own = cls->ownMember(name);
        if (own && !own->is_abstract) {
            impl = own;
        } else {
            // 父类链：父类已实现的抽象方法，子类可继承
            for (ObjClass* p = cls->parent; p && !impl; p = p->parent) {
                const PropertyDescriptor* pit = p->ownMember(name);
                if (pit && !pit->is_abstract) impl = pit;
            }
        }
        if (!impl) {
            JC2_THROW(TypeError, "Class does not implement abstract method '" + name + "'.");
        }
        auto* afn = pd.val.isFunctionClosure() ? pd.val.asFunction() : nullptr;
        auto* ifn = impl->val.isFunctionClosure() ? impl->val.asFunction() : nullptr;
        if (!traitSignatureMatches(afn, ifn)) {
            JC2_THROW(TypeError, "Method '" + name + "' does not match trait signature.");
        }
    }
}

}  // namespace jc

#endif  // JC2_VM_INTERNAL_CLASS_TRAIT_H

