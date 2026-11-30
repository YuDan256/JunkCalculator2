#define _CRT_SECURE_NO_WARNINGS
#include "VM.h"
#include "HelpRouter.h"
#include "../memory/GcHeap.h"
#include "../memory/MatrixBuild.h"
#include "../frontend/Utf8.h"
#include "../frontend/Lexer.h"
#include "../frontend/Parser.h"
#include "../lib/ExtensionBridge.h"
#include "../frontend/Highlight.h"
#include "../compiler/IRBuilder.h"
#include "../compiler/IROptimizer.h"
#include "../compiler/RegisterAllocator.h"
#include "../compiler/Emitter.h"
#include "EngineInterrupt.h"
#include "BytecodeSerializer.h"
#include "../jit/runtime/Deoptimization.h"
#include "../jit/frontend/BytecodeCFG.h"
#include "../jit/frontend/BytecodeToHIR.h"
#include "../jit/pass/DeadPhiElimination.h"
#include "../jit/pass/ConstantFolding.h"
#include "../jit/pass/AlgebraicSimplification.h"
#include "../jit/pass/LoopPromotion.h"
#include "../jit/pass/CSE.h"
#include "../jit/pass/DCE.h"
#include "../jit/pass/GCM.h"
#include "../jit/pass/InstructionSelector.h"
#include "../jit/pass/LivenessAnalysis.h"
#include "../jit/pass/LinearScan.h"
#include "../jit/backend/CodeEmitter.h"
#include "../jit/backend/Disassembler.h"
#include <stdexcept>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace jc {

void ObjTask::clear() {
    delete static_cast<TaskState*>(state);
    state = nullptr;
}

std::string ObjTask::describe() const {
    auto* s = static_cast<TaskState*>(state);
    if (!s) return "<task (INVALID)>";
    const char* status = "PENDING";
    if (s->cancelled) status = "CANCELLED";
    else if (s->failed) status = "FAILED";
    else if (s->done) status = "DONE";
    else if (s->running) status = "RUNNING";
    else if (s->started) status = "SUSPENDED";

    std::string out = "<task";
    if (!s->label.empty()) {
        out += " '";
        for (char ch : s->label) {
            if (ch == '\\' || ch == '\'') out += '\\';
            out += ch;
        }
        out += "'";
    }
    out += " (";
    out += status;
    out += ")>";
    return out;
}
    inline std::filesystem::path to_path(const std::string& utf8_str) {
        return std::filesystem::path(reinterpret_cast<const char8_t*>(utf8_str.c_str()));
    }
    inline std::string from_path(const std::filesystem::path& p) {
        auto u8str = p.u8string();
        return std::string(u8str.begin(), u8str.end());
    }
}

extern bool g_showIR;
extern bool g_showHIR;
extern bool g_showMachineCode;
extern bool g_autoDebug;
extern bool g_profile;
extern bool g_enableJit;

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>

// ★ JIT 调用是宿主栈递归：进入前检查原生栈余量，余量不足就退回解释器（帧数组执行），
//   否则深层递归会把原生栈耗尽，表现为 0xC0000005 而不是 CallFrame stack overflow。
static bool hasNativeStackHeadroom(size_t marginBytes = 256 * 1024) {
    char probe = 0;
    uintptr_t sp = reinterpret_cast<uintptr_t>(&probe);
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    uintptr_t limit = reinterpret_cast<uintptr_t>(tib->StackLimit);
    return sp > limit && (sp - limit) > marginBytes;
}

#undef IN
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

#define JIT_CALLOUT_TRY try {
#define JIT_CALLOUT_CATCH \
    } catch (const ValueException& e) { \
        VM::activeVM->jit_exception_value = e.val; \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    } catch (const Jc2Error& e) { \
        VM::activeVM->jit_exception_value = VM::activeVM->wrapException(e.errorClass, e.typeName, Value(e.message)); \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    } catch (const std::exception& e) { \
        VM::activeVM->jit_exception_value = Value(std::string(e.what())); \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    } catch (...) { \
        VM::activeVM->jit_exception_value = Value("Unknown JIT Exception"); \
        jit::g_jit_pending_exception = 1; \
        return 0; \
    }

#define JIT_CALLOUT_CATCH_VOID \
    } catch (const ValueException& e) { \
        VM::activeVM->jit_exception_value = e.val; \
        jit::g_jit_pending_exception = 1; \
        return; \
    } catch (const Jc2Error& e) { \
        VM::activeVM->jit_exception_value = VM::activeVM->wrapException(e.errorClass, e.typeName, Value(e.message)); \
        jit::g_jit_pending_exception = 1; \
        return; \
    } catch (const std::exception& e) { \
        VM::activeVM->jit_exception_value = Value(std::string(e.what())); \
        jit::g_jit_pending_exception = 1; \
        return; \
    } catch (...) { \
        VM::activeVM->jit_exception_value = Value("Unknown JIT Exception"); \
        jit::g_jit_pending_exception = 1; \
        return; \
    }

namespace jc {

// 判断值是否是 Exception（含子类）的实例（trait 组合也算）
static bool isExceptionInstance(const Value& v) {
    if (!v.isInstance()) return false;
    ObjClass* exceptionClass = VM::activeVM ? VM::activeVM->exceptionClass : nullptr;
    if (!exceptionClass) return false;
    return v.asInstance()->classDef->conformsTo(exceptionClass);
}

// ★ 迭代结束信号：`__next__` 抛出的 StopIteration 被迭代协议当"到头了"吃掉，
//   不当错误往外冒（docs/OOP_MODEL_DESIGN.md §2.1.1 / data/documentation.json 的 __next__）
static bool isStopIteration(const Value& v) {
    ObjClass* cls = err::StopIterationClass;
    if (v.isClass()) {
        auto* c = static_cast<ObjClass*>(v.asObj());
        return c == cls || c->name == "StopIteration" || (cls && c->conformsTo(cls));
    }
    if (!cls || !v.isInstance()) return false;
    return v.asInstance()->classDef->conformsTo(cls);
}
static bool isStopIteration(const Jc2Error& e) {
    return e.errorClass && err::StopIterationClass && e.errorClass == err::StopIterationClass;
}

// trait 签名校验：抽象方法 vs 实现方法（参数名/rest/kwarg/参数类型/返回类型 全相等）
static bool traitSignatureMatches(const ObjClosure* a, const ObjClosure* b) {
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
static void checkTraitDefaultOverride(ObjClass* cls, const std::string& name, ObjClosure* newFn) {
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
static void flattenTrait(ObjClass* tr, std::vector<ObjClass*>& out) {
    if (!tr) return;
    if (std::find(out.begin(), out.end(), tr) != out.end()) return;
    for (auto* ancestor : tr->traits) {
        flattenTrait(ancestor, out);
    }
    out.push_back(tr);
}

// 收集 tr 及全部祖先 trait 的抽象方法（去重）。若某个名字在更派生的 trait 里已被具体实现
// 覆盖，则它不再是待实现的契约（`trait B with I { run(x) = ... }` 即满足了 I 的 run）。
static void collectAbstractMethods(ObjClass* tr, std::vector<std::pair<std::string, PropertyDescriptor>>& out) {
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
static void computeShadowed(const std::vector<ObjClass*>& chain, std::unordered_map<std::string, ObjClass*>& firstBy) {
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
static void applyTrait(ObjClass* cls, ObjClass* tr, std::unordered_set<std::string>& ownMembers) {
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

// ★ 私有属性查找（含 trait 定义、由类复制的 local 属性）。
// 私有属性按「声明它的类」分组存放：实例上是 `privateMembers[声明类][纯名字]`，类上是
// `ObjClass::privateMembers[纯名字]`。派发点的 classContext 未必等于声明它的类（trait 的
// local 属性存在 trait 自己的表里，调用点 classContext 却是 with 它的类），因此这里传入
// **纯私有名**，按固定优先级枚举候选 owner 类，每个候选都到**它自己那一组**里精确匹配。
//   • 私有属性是**词法**的：`self.x` 只看定义"正在执行的这段代码"的类（closure 的
//     owner_class），所以父类方法读到的永远是父类自己那份私有，子类声明同名私有只影响
//     子类自己的访问点，不会把父类那份顶掉；不同类同名私有互不影响。反过来，子类方法
//     不能引用祖先声明的私有属性——编译期在那个类里找不到声明，会按公开属性访问处理，
//     运行期得到"属性不存在"的错误。
//   • 词法类里没有该名字时才回退到 classContext 与实例类链（最派生 → 祖先，含各级 trait
//     表）。回退服务于这几类情形：trait 的 local 属性存在 trait 自己的表里（调用点
//     classContext 却是 with 它的类）、闭包在非方法上下文中执行时词法类为空、以及运行期
//     才知道落在哪一层的私有属性派发。
// 因此顺序为：词法定义类自身 → classContext → 实例实际类链（最派生 → 祖先，含各自 trait
// 表）。全程精确匹配，无后缀/模糊扫描。
static void collectPrivateCandidates(const ObjClass* lexical, ObjClass* ctx, ObjClass* instCls,
                                     std::vector<ObjClass*>& out) {
    auto add = [&out](ObjClass* c) {
        if (c && std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
    };
    // ★ 有词法定义类时，私有成员只能按词法类解析：
    //   定义类本身 + 它组合的 trait。绝不回退到 receiver 的实例类链，
    //   否则 A 的私有方法值在 B 上调用时会读到 B 的同名 private。
    if (lexical) {
        add(const_cast<ObjClass*>(lexical));
        for (auto* t : lexical->traits) {
            add(t);
            for (auto* tt : t->traits) add(tt);
        }
        return;
    }
    // 无词法类的闭包才使用运行时回退：
    // classContext -> 实例实际类链（最派生 -> 祖先，含各级 trait）
    add(ctx);
    for (ObjClass* p = instCls; p; p = p->parent) {
        add(p);
        for (auto* t : p->traits) add(t);
    }
}

bool VM::findPrivateMember(ObjClass* cls, ObjInstance* inst, const std::string& name,
                           Value*& foundVal, PropFlags& foundFlags, ObjClass* lexical, ObjClass** foundIn,
                           bool allowFieldDecl) {
    foundVal = nullptr;
    foundFlags = PropFlags{};
    if (foundIn) *foundIn = nullptr;

    // ① 实例上的私有存储（属性值、实例化的闭包），按候选 owner 顺序匹配
    std::vector<ObjClass*> candidates;
    collectPrivateCandidates(lexical, cls, inst ? inst->classDef : nullptr, candidates);

    if (inst) {
        for (ObjClass* c : candidates) {
            if (inst->ownStoragePrivate(c, name, foundVal, foundFlags)) {
                if (foundIn) *foundIn = c;
                return true;
            }
        }
    }

    // ② 候选 owner 类自己的私有属性表（闭包模板、static）
    for (ObjClass* c : candidates) {
        const PropertyDescriptor* pd = c->ownPrivate(name);
        if (pd) {
            if (inst && pd->is_static) {
                // An instance receiver cannot see a private static; keep
                // looking for an instance member instead.
            } else if (!inst && !pd->is_static) {
                // A class receiver cannot see a private instance method; fall
                // through to the class static bag.
            } else {
                // 实例私有字段的类表项只是字段声明登记（没有实例值）。
                // 读取路径必须跳过；SET_PRIVATE 写入路径允许命中，随后在实例上建字段。
                if (inst && pd->is_field_decl && !allowFieldDecl) continue;
                foundVal = const_cast<Value*>(&pd->val);
                foundFlags = ObjInstance::toFlags(*pd);
                if (foundIn) *foundIn = c;
                return true;
            }
        }
        // Private static fields live in the class static bag with is_local.
        // An instance receiver never sees this entry.
        if (!inst) {
            auto pit = c->properties.find(name);
            if (pit != c->properties.end() && pit->second.is_local && pit->second.is_static && !pit->second.is_field_decl) {
                foundVal = &pit->second.val;
                foundFlags = ObjInstance::toFlags(pit->second);
                if (foundIn) *foundIn = c;
                return true;
            }
        }
    }
    return false;
}

bool VM::findPrivateMember(const Value& obj, const std::string& name,
                           Value*& foundVal, PropFlags& foundFlags, ObjClass* lexical, ObjClass** foundIn) {
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        return findPrivateMember(inst->classDef, inst, name, foundVal, foundFlags, lexical, foundIn);
    }
    if (obj.isClass()) {
        return findPrivateMember(static_cast<ObjClass*>(obj.asObj()), nullptr, name, foundVal, foundFlags, lexical, foundIn);
    }
    foundVal = nullptr;
    foundFlags = PropFlags{};
    if (foundIn) *foundIn = nullptr;
    return false;
}

// 核心索引赋值（定义在下方 JIT callout 区域；解释器 INDEX_SET 也复用）
static Value vmIndexSetCore(VM* vm, Value obj, std::vector<Value>& args, Value val);

// ★ 用户构造函数查找（沿 parent 链，取第一个定义了 init 的类）
ObjClosure* VM::findInitMethod(ObjClass* cls) {
    return cls ? cls->findInitUp() : nullptr;
}

// ★ 拷贝一份闭包模板：共享字节码/函数对象/upvalue，只把"这一个实例"的身份独立出来。
//   有捕获的方法每实例一份（§2.4），所以不能直接共享 ObjClosure 本体。
ObjClosure* VM::copyClosureTemplate(const ObjClosure* src) {
    if (!src) return nullptr;
    ObjClosure* c = GcHeap::get().allocate<ObjClosure>(src->paramNames, src->isRef, src->rawBody, src->body, src->restName);
    // ★ 必须从**这里**就把副本钉住：下面这一长串赋值里会再分配 GC 堆对象
    //   （paramTypes 上的 Value、defaultValues …），任何一次
    //   分配都可能触发 collectGarbage()。此刻 c 还没有任何根（refCount 还是 0，
    //   `objects_` 里的裸链不算根），mark 扫不到它，sweep 就会把它当垃圾回收，
    //   于是调用方后面拿到的是一块已释放内存 —— 实测表现为 ASan 在
    //   ~Value/operator= 上抓到 heap-use-after-free，Release 下退化成随机 0xC0000005。
    //   调用方（snapshotMembers）自己那层 GcObjGuard 包不住这段窗口，太晚了。
    GcObjGuard copyGuard(c);
    c->isConst = src->isConst;
    c->upvalueCount = src->upvalueCount;
    if (src->upvalueCount > 0 && src->upvalues) {
        c->upvalues = new ObjUpVal*[src->upvalueCount];
        for (int i = 0; i < src->upvalueCount; ++i) c->upvalues[i] = src->upvalues[i];
    }
    c->paramTypesCount = src->paramTypesCount;
    if (src->paramTypes && src->paramTypesCount > 0) {
        c->paramTypes = new Value[src->paramTypesCount];
        for (int i = 0; i < src->paramTypesCount; ++i) c->paramTypes[i] = src->paramTypes[i];
    }
    c->returnType = src->returnType;
    c->nativeFn = src->nativeFn;
    c->compiledFnIndex = src->compiledFnIndex;
    c->defaultValues = src->defaultValues;
    c->kwargNames = src->kwargNames;
    c->kwargIsRef = src->kwargIsRef;
    c->kwargIsConst = src->kwargIsConst;
    c->kwargsName = src->kwargsName;
    c->kwargHasDefault = src->kwargHasDefault;
    c->kwargDefaultValueTexts = src->kwargDefaultValueTexts;
    c->isTokenMacro = src->isTokenMacro;
    c->is_local = src->is_local;
    c->owner_class = src->owner_class;
    return c;
}

// ★ 构造快照（docs/OOP_MODEL_DESIGN.md §2.4 / §六 第 9 步）
void VM::snapshotMembers(ObjClass* cls, const Value& self) {
    if (!cls || !self.isInstance()) return;
    ObjInstance* inst = self.asInstance();
    if (cls->is_native) return;

    if (!cls->slotNames.empty()) {
        const size_t n = cls->slotNames.size();
        for (size_t i = 0; i < n; ++i) {
            const std::string& name = cls->slotNames[i];
            const PropertyDescriptor* pd = nullptr;
            for (ObjClass* c = cls; c; c = c->parent) {
                const PropertyDescriptor* pit = c->ownMember(name);
                if (pit) { pd = pit; break; }
            }
            if (!pd) continue;
            if (pd->is_static) continue;                        // static 只住类袋子（§2.7）
            // 字段（含私有字段）的值由字段初始化器写，快照不碰：它的模板只带标志、
            // 没有值，抄进去会变成一个"已存在"的成员，字段初始化器的 DEFINE_PROP 就会报重定义。
            if (pd->is_field_decl || pd->val.isUninit()) continue;
            Value val = pd->val;
            if (val.isFunctionClosure()) {
                ObjClosure* fn = val.asFunction();
                if (fn->hasCaptures()) {
                    ObjClosure* copy = copyClosureTemplate(fn);
                    GcObjGuard copyGuard(copy);
                    inst->insertSlot(static_cast<int>(i), Value(copy));
                    continue;
                }
            }
            inst->insertSlot(static_cast<int>(i), val);
        }
    }

    // ★ 私有属性不参与槽位编号，这里按「声明类」把闭包模板落到实例的私有表。
    //   有捕获的方法必须每实例一份副本，否则不同实例会共享同一份捕获环境。
    //   私有数据属性不抄：它们的值由初始化器经 DEFINE_PRIVATE 写进各自的私有表。
    auto snapshotPrivateOf = [&](ObjClass* owner) {
        for (const auto& [name, pd] : owner->privateMembers) {
            if (pd.is_static || pd.is_field_decl || pd.val.isUninit()) continue;
            if (!pd.val.isFunctionClosure()) continue;
            ObjClosure* fn = pd.val.asFunction();
            if (fn->hasCaptures()) {
                ObjClosure* copy = copyClosureTemplate(fn);
                GcObjGuard copyGuard(copy);
                inst->putPrivate(owner, name, Value(copy), pd.is_const);
            } else {
                inst->putPrivate(owner, name, pd.val, pd.is_const);
            }
        }
    };
    for (ObjClass* c = cls; c; c = c->parent) {
        snapshotPrivateOf(c);
        for (auto* t : c->traits) snapshotPrivateOf(t);
    }
}

namespace {
// 构造期的字段初始化与析构期 finalize 都不具备可挂起的执行上下文：进入这些
// 作用域时禁止任务让出，违反者会得到明确错误而不是静默丢数据。
struct NonSuspendableScope {
    VM* vm;
    const char* prev;
    NonSuspendableScope(VM* v, const char* ctx) : vm(v), prev(v->nonSuspendableContext) {
        ++vm->nonSuspendableDepth;
        vm->nonSuspendableContext = ctx;
    }
    ~NonSuspendableScope() {
        --vm->nonSuspendableDepth;
        vm->nonSuspendableContext = prev;
    }
};
}  // namespace

// ★ 字段默认值初始化：祖先类 → 本类；每一级先跑其 trait 表里的初始化器（trait 声明顺序，
//   后者覆盖先者），再跑该级自身的成员初始化器。每个初始化器以「声明它的类」同时作为
//   self 的类上下文与词法类，从而让私有字段按各自的 classId 落键、互不覆盖。
void VM::runFieldInitializers(ObjClass* cls, const Value& self) {
    if (!cls) return;
    auto runOne = [&](ObjClass* declClass, ObjClass* ownerChain) {
        if (!declClass->hasFieldInit()) return;
        ObjClosure* fn = declClass->fieldInitFn.val.asFunction();
        if (!fn->isBytecode()) return;
        NonSuspendableScope scope(this, "field initializer");
        callVMFunction(fn->compiledFnIndex, {}, fn, self, Value(ownerChain ? ownerChain : declClass));
    };
    std::vector<ObjClass*> chain;
    for (ObjClass* p = cls; p; p = p->parent) chain.push_back(p);
    std::reverse(chain.begin(), chain.end());
    for (ObjClass* p : chain) {
        for (auto* t : p->traits) runOne(t, t);
        runOne(p, p);
    }
}

// ★ 实例化统一入口：分配实例 → 字段默认值 → 用户 init（若存在且为可调用闭包）
void VM::runFieldInitializersAndInit(ObjClass* cls, const Value& self, const std::vector<Value>& initArgs) {
    runFieldInitializers(cls, self);
    ObjClosure* initMethod = findInitMethod(cls);
    if (!initMethod) {
        checkRequiredMembersInitialized(cls, self);
        return;
    }
    if (initMethod->isBytecode()) {
        callVMFunction(initMethod->compiledFnIndex, initArgs, initMethod, self, Value(cls));
    } else if (initMethod->isNative()) {
        helpers::nativeSelfStack.push_back(self);
        helpers::nativeClassStack.push_back(Value(cls));
        // NOLINTNEXTLINE(bugprone-empty-catch) — 与原有各调用点保持一致：确保栈平衡
        try {
            auto& fn = std::any_cast<NativeCallable&>(initMethod->nativeFn);
            fn(initArgs);
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
    }
    checkRequiredMembersInitialized(cls, self);
}

// ★ 构造收口检查（省略初值的成员必须已赋值）
//   判据落在**实例槽位/属性位图**上，与描述符里存的是 none 还是 uninit 无关：
//   - 带初值的字段：值由各级 <fieldinit> 写入 ⇒ 构造结束时已存在；
//   - 省略初值的字段：进不了 <fieldinit>（IRBuilder 不注入）⇒ 只有用户在 init 里赋值才会存在；
//   - 方法（闭包）住类表、static 住类袋子，都不在实例上，故跳过；
//   - 该检查只在「正常构造」这条路径上执行（copy/反序列化等其他路径不经过本函数），
//     且在阶段 1 之前「省略初值」根本无法通过解析，故对既有代码只会是空操作。
void VM::checkRequiredMembersInitialized(ObjClass* cls, const Value& self) {
    if (!cls || !self.isInstance() || cls->is_native) return;
    ObjInstance* inst = self.asInstance();

    // 实例自有成员的「纯名」集合（只读；不解引用可疑对象、不触发任何 dunder）
    std::vector<std::string> ownPlain;
    inst->ownForEach([&](const std::string& k, const PropertyDescriptor&) { ownPlain.push_back(k); });

    const size_t n = cls->slotNames.size();
    for (size_t i = 0; i < n; ++i) {
        const std::string& key = cls->slotNames[i];
        const PropertyDescriptor* pd = nullptr;
        for (ObjClass* c = cls; c; c = c->parent) {
            const PropertyDescriptor* pit = c->ownMember(key);
            if (pit) { pd = pit; break; }
        }
        if (!pd) continue;
        if (!pd->is_field_decl) continue;          // 只查「只写名字、没有初值」的声明
        if (pd->is_static) continue;               // static 住类袋子
        if (pd->val.isFunctionClosure()) continue; // 方法不进实例

        const std::string& shown = key;
        bool assigned = false;
        for (const auto& op : ownPlain) {
            if (op == shown) { assigned = true; break; }
        }
        if (!assigned) {
            for (ObjClass* c = cls; c; c = c->parent) {
                if (inst->hasPrivate(c, shown)) { assigned = true; break; }
            }
        }
        if (assigned) continue;                    // 已赋值：<fieldinit> 或用户 init
        JC2_THROW(RuntimeError, "member '" + shown + "' was not initialized in init()");
    }

    // ★ 私有属性不参与槽位编号，因此"省略初值的私有属性"要在私有表里单独查：
    //   漏了这里就等于把私有属性的必填校验放空。
    for (ObjClass* c = cls; c; c = c->parent) {
        for (const auto& [name, pd] : c->privateMembers) {
            if (!pd.is_field_decl || pd.is_static) continue;
            if (pd.val.isFunctionClosure()) continue;
            if (!inst->hasPrivate(c, name))
                JC2_THROW(RuntimeError, "member '" + name + "' was not initialized in init()");
        }
    }

    // `x: T` without an initializer is checked once, after construction.
    // The checker is synthesized by IRBuilder and stored as <fieldcheck>.
    for (ObjClass* c = cls; c; c = c->parent) {
        const PropertyDescriptor* checker = nullptr;
        auto mit = c->members.find(JC2_FIELD_CHECK_NAME);
        if (mit != c->members.end()) checker = &mit->second;
        else {
            auto pit = c->properties.find(JC2_FIELD_CHECK_NAME);
            if (pit != c->properties.end()) checker = &pit->second;
        }
        if (!checker || !checker->val.isFunctionClosure()) continue;
        ObjClosure* closure = checker->val.asFunction();
        if (closure->isBytecode()) {
            callVMFunction(closure->compiledFnIndex, {}, closure, self, Value(c));
        }
    }
}

static inline bool jc2_jit_value_is_instance(uint64_t bits) {
    return Value::fromRawBits(bits).isInstance();
}

// ★ 这些 callout 会执行脚本 dunder；操作数是实例时请求去优化，交解释器重放该指令。
static inline uint64_t jc2_jit_deopt_to_interpreter() {
    jit::g_jit_operation_deopt = 1;
    return 0;
}

uint64_t jc2_jit_call_helper(uint64_t callee_bits, Value* current_regs, uint64_t* arg_bits, uint32_t argc) {
    JIT_CALLOUT_TRY
    (void)current_regs;
    Value callee = Value::fromRawBits(callee_bits);
    std::vector<Value> args(argc);
    for (uint32_t i = 0; i < argc; ++i) args[i] = Value::fromRawBits(arg_bits[i]);
    
    while (true) {
        if (callee.isString()) {
            const std::string& tag = callee.asString();
            Value gVal = VM::activeVM->getGlobal(tag);
            if (!gVal.isNone()) {
                callee = gVal;
                continue;
            } else {
                auto nIt = VM::activeVM->getNativeBuiltins().find(tag);
                if (nIt != VM::activeVM->getNativeBuiltins().end()) {
                    callee = VM::activeVM->getBuiltinClosure(tag);
                    continue;
                } else {
                    JC2_THROW(RuntimeError, "Unknown function or not callable '" + tag + "'.");
                }
            }
        }

        if (callee.isType()) {
            ObjTypeDef* td = static_cast<ObjTypeDef*>(callee.asObj());
            if (td->converter) {
                Value res = VM::activeVM->callTypeConverter(td, static_cast<int>(argc), 0, args.data());
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            }
            if (td->types.size() == 1 && std::holds_alternative<BuiltinType>(td->types[0])) {
                BuiltinType bt = std::get<BuiltinType>(td->types[0]);
                if (bt == BuiltinType::TYPE_DEF) {
                    if (argc != 1) JC2_THROW(TypeError, "type() expects 1 argument.");
                    Value v = args[0];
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
                    Value res(internType(std::move(newTypes)));
                    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                    return res.as_bits;
                }
            }
            JC2_THROW(TypeError, "This type object is not callable.");
        }

        if (callee.isFunctionClosure()) {
            ObjClosure* cl = callee.asFunction();
            if (cl->isBytecode()) {
                int fnIdx = cl->compiledFnIndex;
                Value res = VM::activeVM->callVMFunction(fnIdx, args, cl, Value::none(), Value::none());
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            } else if (cl->isNative()) {
                // ★ 与解释器 execCall 的 native 分支保持一致：只要声明了 rest/仅关键字/kwargs，
                //   一律走 alignArguments，把 rest 收集成 list（否则 print 等变参函数收到未打包的字符串）。
                const std::vector<Value>* argPtr = &args;
                std::vector<Value> aligned;
                bool hasRest = !cl->restName.empty() || !cl->kwargNames.empty() || !cl->kwargsName.empty();
                if (hasRest) {
                    aligned = VM::activeVM->alignArguments(static_cast<int>(argc), 0, args.data(),
                        cl->paramNames, cl->restName, cl->kwargNames, cl->kwargsName,
                        Value::none(), cl->kwargHasDefault);
                    argPtr = &aligned;
                }
                auto factoryIt = VM::activeVM->nativeOperationFactories.find(cl);
                if (factoryIt != VM::activeVM->nativeOperationFactories.end()) {
                    if (factoryIt->second(Value::none(), *argPtr)) {
                        jit::g_jit_operation_deopt = 1;
                        return 0;
                    }
                }
                helpers::nativeSelfStack.push_back(Value::none());
                helpers::nativeClassStack.push_back(cl->owner_class ? Value(cl->owner_class) : Value::none());
                Value res;
                try {
                    auto& fn = std::any_cast<NativeCallable&>(cl->nativeFn);
                    res = fn(*argPtr);
                } catch (...) {
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                    throw;
                }
                helpers::nativeSelfStack.pop_back();
                helpers::nativeClassStack.pop_back();
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            }
        } else if (callee.isClass()) {
            auto cls = static_cast<ObjClass*>(callee.asObj());
            if (cls->isTrait) JC2_THROW(TypeError, "'" + cls->name + "' is a trait and cannot be instantiated.");
            if (cls->native_allocator) {
                Value res = cls->native_allocator(args);
                VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                return res.as_bits;
            }
            auto instance = GcHeap::get().allocate<ObjInstance>();
            Value res(instance);
            GcValueGuard guard(res);
            instance->classDef = cls;
            VM::activeVM->snapshotMembers(cls, res);   // ★ 构造快照：类模板 → 实例成员（docs/OOP_MODEL_DESIGN.md §2.4）
            
            // ★ 与解释器的类调用分支保持一致（VM.cpp 解释器路径）：
            //   ① 先跑字段默认值初始化器 ② 用 findInitMethod 查找初始化器
            //   （初始化器不在 cls->properties 里，自建查找会漏掉，导致实例缺少字段）。
            VM::activeVM->runFieldInitializers(cls, res);
            ObjClosure* initMethod = VM::activeVM->findInitMethod(cls);
            if (!initMethod) VM::activeVM->checkRequiredMembersInitialized(cls, res);
            
            if (initMethod) {
                if (initMethod->isBytecode()) {
                    VM::activeVM->callVMFunction(initMethod->compiledFnIndex, args, initMethod, res, Value(cls));
                } else if (initMethod->isNative()) {
                    helpers::nativeSelfStack.push_back(res);
                    helpers::nativeClassStack.push_back(Value(cls));
                    auto& fn = std::any_cast<NativeCallable&>(initMethod->nativeFn);
                    fn(args);
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                }
            }
            VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
            return res.as_bits;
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
                    Value res = VM::activeVM->callVMFunction(method->compiledFnIndex, args, method, callee, Value(owningClass));
                    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                    return res.as_bits;
                } else if (method->isNative()) {
                    helpers::nativeSelfStack.push_back(callee);
                    helpers::nativeClassStack.push_back(Value(owningClass));
                    Value res;
                    try {
                        auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
                        res = fn(args);
                    } catch (...) {
                        helpers::nativeSelfStack.pop_back();
                        helpers::nativeClassStack.pop_back();
                        throw;
                    }
                    helpers::nativeSelfStack.pop_back();
                    helpers::nativeClassStack.pop_back();
                    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
                    return res.as_bits;
                }
            }
        }
        JC2_THROW(InternalError, "Target is not callable.");
    }
    JIT_CALLOUT_CATCH
}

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

void VM::registerBuiltin(const std::string& name, NativeCallable fn, std::set<int> arity, std::vector<std::string> paramNames, std::string restName, std::vector<std::string> kwargNames, std::string kwargsName, int kwargDefaultCount, std::vector<std::string> kwargDefaultValueTexts, std::vector<TypeSig> paramTypes, TypeSig returnType) {
    nativeBuiltins[name] = fn;
    builtinArity[name] = arity;
    builtinParamNames[name] = paramNames;
    builtinRestName[name] = std::move(restName);
    builtinKwargNames[name] = std::move(kwargNames);
    builtinKwargsName[name] = std::move(kwargsName);
    builtinKwargDefaultCount[name] = kwargDefaultCount;
    builtinKwargDefaultValueTexts[name] = std::move(kwargDefaultValueTexts);
    builtinParamTypes[name] = std::move(paramTypes);
    builtinReturnType[name] = std::move(returnType);
    if (name == "len" || name == "str" || name == "print") {
        ProtocolKind kind = name == "len" ? ProtocolKind::Len
                          : (name == "str" ? ProtocolKind::Str : ProtocolKind::Print);
        nameOperationFactories[name] = [this, kind](const std::vector<Value>& args) {
            return makeProtocolOperation(kind, args, " ", "\n");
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
            if (args.size() != 1 || !args[0].isInstance()) return nullptr;
            if (findDunder(args[0], "__repr__").first) return makeDunderOperation(args[0], "__repr__", {}, 2);
            if (findDunder(args[0], "__str__").first) return makeDunderOperation(args[0], "__str__", {}, 2);
            return nullptr;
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
        auto ait = builtinArity.find(name);
        auto pit = builtinParamNames.find(name);
        auto rit = builtinRestName.find(name);
        auto kwit = builtinKwargNames.find(name);
        auto kwnit = builtinKwargsName.find(name);
        auto kwdcit = builtinKwargDefaultCount.find(name);
        auto kwdtit = builtinKwargDefaultValueTexts.find(name);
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
        if (ait != builtinArity.end() && !ait->second.empty()) {
            int minA = *ait->second.begin();
            int maxA = *ait->second.rbegin();
            if (closure->paramNames.empty()) {
                for (int j = 0; j < maxA; ++j) {
                    closure->paramNames.push_back("_" + std::to_string(j));
                    closure->isRef.push_back(false);
                }
            }
            for (int j = minA; j < maxA; ++j) {
                closure->defaultValues.push_back(Value::uninit());
            }
        }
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

ObjUpVal* VM::captureUpvalue(int regIndex) {
    ObjUpVal* prevUpval = nullptr;
    ObjUpVal* upval = openUpvalues;
    while (upval != nullptr && upval->stackIndex > regIndex) {
        prevUpval = upval;
        upval = upval->nextOpen;
    }

    if (upval != nullptr && upval->stackIndex == regIndex) {
        return upval;
    }

    ObjUpVal* createdUpval = GcHeap::get().allocate<ObjUpVal>();
    createdUpval->location = &registers[regIndex];
    createdUpval->stackIndex = regIndex;
    createdUpval->nextOpen = upval;

    if (prevUpval == nullptr) {
        openUpvalues = createdUpval;
    } else {
        prevUpval->nextOpen = createdUpval;
    }

    return createdUpval;
}

void VM::runDefersDownTo(int targetBase, Value* currentException) {
    while (static_cast<int>(deferStack.size()) > targetBase) {
        ObjClosure* closure = deferStack.back();
        deferStack.pop_back();
        try {
            callVMFunction(closure->compiledFnIndex, {}, closure, Value::none(), Value::none());
        } catch (const ValueException& ex) {
            if (currentException) {
                Value deferEx = wrapException(nullptr, "Exception", ex.val);
                auto inst = currentException->asInstance();
                if (inst) {
                    if (inst->ownHas("suppressed")) {Value suppList = *inst->ownGet("suppressed");
                        if (suppList.isObjType(ObjType::LIST)) {
                            static_cast<ObjList*>(suppList.asObj())->vec.push_back(deferEx);
                        }}

                }
            } else {
                throw;
            }
        } catch (const std::exception& ex) {
            if (currentException) {
                Value deferEx = wrapException(nullptr, "Exception", Value(ex.what()));
                auto inst = currentException->asInstance();
                if (inst) {
                    if (inst->ownHas("suppressed")) {Value suppList = *inst->ownGet("suppressed");
                        if (suppList.isObjType(ObjType::LIST)) {
                            static_cast<ObjList*>(suppList.asObj())->vec.push_back(deferEx);
                        }}

                }
            } else {
                throw;
            }
        } catch (...) {
            if (currentException) {
                Value deferEx = wrapException(nullptr, "Exception", Value("Unknown Error in defer"));
                auto inst = currentException->asInstance();
                if (inst) {
                    if (inst->ownHas("suppressed")) {Value suppList = *inst->ownGet("suppressed");
                        if (suppList.isObjType(ObjType::LIST)) {
                            static_cast<ObjList*>(suppList.asObj())->vec.push_back(deferEx);
                        }}

                }
            } else {
                throw;
            }
        }
    }
}

void VM::closeUpvalues(int lastRegIndex) {
    while (openUpvalues != nullptr && openUpvalues->stackIndex >= lastRegIndex) {
        ObjUpVal* upval = openUpvalues;
        upval->closed = *upval->location;
        upval->location = &upval->closed;
        openUpvalues = upval->nextOpen;
    }
}

void VM::populateRefParams(CallFrame& newFrame, const CompiledFunction* fn) {
    if (fn->refCount == 0) {
        newFrame.refParamsBase = -1;
        pendingCallRefs.clear();
        return;
    }

    // 在寄存器窗口末尾分配引用参数槽
    newFrame.refParamsBase = newFrame.registerBase + fn->localCount;
    
    int refIdx = 0;
    for (int i = 0; i < fn->maxArity; ++i) {
        if (i < static_cast<int>(fn->paramIsRef.size()) && fn->paramIsRef[i]) {
            ObjUpVal* providedRef = nullptr;
            bool providedIsConst = false;
            for (auto& pr : pendingCallRefs) {
                if (pr.argIndex == i) {
                    providedRef = pr.upval;
                    providedIsConst = pr.isConst;
                    break;
                }
            }
            bool isConstRefParam = i < static_cast<int>(fn->paramIsConst.size()) && fn->paramIsConst[i];
            if (providedIsConst && !isConstRefParam) {
                std::string paramName = i < static_cast<int>(fn->paramNames.size()) ? fn->paramNames[i] : "?";
                JC2_THROW(RuntimeError, "Cannot pass const variable to ref parameter '" + paramName + "'.");
            }
            if (providedRef) {
                registers[newFrame.refParamsBase + refIdx] = Value(providedRef);
            } else if (isConstRefParam) {
                // Read-only ref parameters may bind a temporary; writes are impossible.
                ObjUpVal* dummy = GcHeap::get().allocate<ObjUpVal>();
                dummy->closed = registers[newFrame.registerBase + i];
                dummy->location = &dummy->closed;
                registers[newFrame.refParamsBase + refIdx] = Value(dummy);
            } else {
                std::string paramName = i < static_cast<int>(fn->paramNames.size()) ? fn->paramNames[i] : "?";
                JC2_THROW(TypeError, "Cannot pass a non-lvalue to ref parameter '" + paramName + "'.");
            }
            refIdx++;
        }
    }
    pendingCallRefs.clear();
}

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

std::string VM::getTypeName(const Value& val) {
    if (val.isUninit()) return "Uninitialized";
    return val.typeName();
}

static const std::string DUNDER_ADD = "__add__";
static const std::string DUNDER_RADD = "__radd__";
static const std::string DUNDER_SUB = "__sub__";
static const std::string DUNDER_RSUB = "__rsub__";
static const std::string DUNDER_MUL = "__mul__";
static const std::string DUNDER_RMUL = "__rmul__";
static const std::string DUNDER_DIV = "__div__";
static const std::string DUNDER_RDIV = "__rdiv__";
static const std::string DUNDER_IDIV = "__idiv__";
static const std::string DUNDER_RIDIV = "__ridiv__";
static const std::string DUNDER_LDIV = "__ldiv__";
static const std::string DUNDER_RLDIV = "__rldiv__";
static const std::string DUNDER_MOD = "__mod__";
static const std::string DUNDER_RMOD = "__rmod__";
static const std::string DUNDER_POW = "__pow__";
static const std::string DUNDER_RPOW = "__rpow__";
static const std::string DUNDER_NEG = "__neg__";
static const std::string DUNDER_BITNOT = "__bitnot__";
static const std::string DUNDER_BITAND = "__bitand__";
static const std::string DUNDER_RBITAND = "__rbitand__";
static const std::string DUNDER_BITOR = "__bitor__";
static const std::string DUNDER_RBITOR = "__rbitor__";
static const std::string DUNDER_BITXOR = "__bitxor__";
static const std::string DUNDER_RBITXOR = "__rbitxor__";
static const std::string DUNDER_LSHIFT = "__lshift__";
static const std::string DUNDER_RLSHIFT = "__rlshift__";
static const std::string DUNDER_RSHIFT = "__rshift__";
static const std::string DUNDER_RRSHIFT = "__rrshift__";
static const std::string DUNDER_EQ = "__eq__";
static const std::string DUNDER_NEQ = "__neq__";
static const std::string DUNDER_LT = "__lt__";
static const std::string DUNDER_LE = "__le__";
static const std::string DUNDER_GT = "__gt__";
static const std::string DUNDER_GE = "__ge__";
static const std::string DUNDER_CMP = "__cmp__";
static const std::string DUNDER_RCMP = "__rcmp__";
static const std::string DUNDER_GETITEM = "__getitem__";
static const std::string DUNDER_SETITEM = "__setitem__";
static const std::string DUNDER_GETATTR = "__getattr__";
static const std::string DUNDER_SETATTR = "__setattr__";
static const std::string DUNDER_CALL = "__call__";
static const std::string DUNDER_ITER = "__iter__";
static const std::string DUNDER_NEXT = "__next__";
static const std::string DUNDER_STR = "__str__";
static const std::string DUNDER_BOOL = "__bool__";
static const std::string DUNDER_CONTAINS = "__contains__";
static const std::string DUNDER_SUBSET = "__subsets__";
static const std::string DUNDER_UNPACK = "__unpack__";
static const std::string DUNDER_MAPPING = "__mapping__";

std::pair<ObjClosure*, ObjClass*> VM::findDunder(const Value& val, const std::string& name) {
    if (!val.isInstance()) return {nullptr, nullptr};
    auto inst = val.asInstance();
    // ★ dunder 只在类域解析（docs/OOP_MODEL_DESIGN.md §2.1）：语言协议不看实例袋子里的那份，
    //   `d.__len__ = f` 对 `len(d)` 无效（与 Python 一致）。
    auto c = inst->classDef;
    while (c) {
        const PropertyDescriptor* pit = c->findMember(name);
        if (pit && !pit->is_static && pit->val.isFunctionClosure()) {
            return {pit->val.asFunction(), c};
        }
        c = c->parent;
    }
    return {nullptr, nullptr};
}

bool VM::evaluateTruthiness(const Value& val) {
    if (val.isInstance()) {
        auto [method, owner] = findDunder(val, DUNDER_BOOL);
        if (method) {
            return callDunder(val, method, owner, {}).truthy();
        }
    }
    return val.truthy();
}

void VM::suspendTask(ObjTask* task, const Value& yielded, int yieldRegister) {
    if (nonSuspendableDepth > 0) {
        JC2_THROW(RuntimeError, std::string("yield is not allowed in ") +
            (nonSuspendableContext ? nonSuspendableContext : "this context") + ".");
    }
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) return;
    int root = taskRootDepth;
    int rootBase = frames[root].registerBase;
    state->frames.clear();
    for (int i = root; i < frameCount; ++i) {
        CallFrame* f = &frames[i];
        TaskFrameSnapshot snap;
        snap.function = f->function;
        snap.chunk = f->chunk;
        snap.ip = f->ip;
        snap.returnRegister = f->returnRegister;
        snap.deferBase = f->deferBase;
        snap.closure = f->closure;
        snap.selfContext = f->selfContext;
        snap.classContext = f->classContext;
        snap.jitReturnSlot = f->jitReturnSlot;
        snap.pendingReturnValue = f->pendingReturnValue;
        snap.hasPendingReturn = f->hasPendingReturn;
        snap.operation = f->operation;
        snap.pendingDefers = f->pendingDefers;
        snap.deferRunActive = f->deferRunActive;
        snap.exceptionDeferFrame = f->exceptionDeferFrame;
        snap.failureDeferFrame = f->failureDeferFrame;
        int count = f->function->localCount + f->function->refCount + 64;
        snap.registers.resize(count);
        for (int k = 0; k < count; ++k) snap.registers[k] = registers[f->registerBase + k];
        for (const auto& h : exceptionHandlers) {
            if (h.frameIndex == i) snap.handlers.push_back({h.ip, h.errReg, h.deferBase, h.silent, h.includeStackDepth});
        }
        snap.yieldRegister = (i == frameCount - 1) ? yieldRegister : -1;
        state->frames.push_back(std::move(snap));
    }
    closeUpvalues(rootBase);
    for (int i = frameCount - 1; i >= root; --i) {
        CallFrame* f = &frames[i];
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= i) exceptionHandlers.pop_back();
        int clearBase = f->registerBase;
        int clearCount = f->function->localCount + f->function->refCount;
        for (int k = 0; k < clearCount; ++k) registers[clearBase + k] = Value::none();
        f->selfContext = Value::none();
        f->classContext = Value::none();
        f->jitReturnSlot = Value::none();
        frameCount--;
    }
    int taskDeferBase = frames[root].deferBase;
    if (static_cast<size_t>(taskDeferBase) < deferStack.size()) {
        state->defers.assign(deferStack.begin() + taskDeferBase, deferStack.end());
        deferStack.resize(taskDeferBase);
    }
    taskYieldValue = yielded;
    taskYielded = true;
}

void VM::restoreTaskFrames(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) return;
    int rootBase = 0;
    if (frameCount > 0) {
        CallFrame* current = &frames[frameCount - 1];
        rootBase = current->registerBase + current->function->localCount + current->function->refCount;
    }
    taskRootDepth = frameCount;
    for (auto& snap : state->frames) {
        if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
        CallFrame& f = frames[frameCount];
        f.function = snap.function;
        f.chunk = snap.chunk;
        f.ip = snap.ip;
        f.registerBase = rootBase;
        f.returnRegister = snap.returnRegister;
        f.closure = snap.closure;
        f.refParamsBase = -1;
        f.deferBase = snap.deferBase;
        f.selfContext = snap.selfContext;
        f.classContext = snap.classContext;
        f.jitReturnSlot = snap.jitReturnSlot;
        f.pendingReturnValue = snap.pendingReturnValue;
        f.hasPendingReturn = snap.hasPendingReturn;
        f.operation = snap.operation;
        f.pendingDefers = snap.pendingDefers;
        f.deferRunActive = snap.deferRunActive;
        f.exceptionDeferFrame = snap.exceptionDeferFrame;
        f.failureDeferFrame = snap.failureDeferFrame;
        int count = static_cast<int>(snap.registers.size());
        for (int k = 0; k < count; ++k) registers[rootBase + k] = snap.registers[k];
        for (const auto& saved : snap.handlers) {
            ExceptionHandler h;
            h.frameIndex = frameCount;
            h.ip = saved.ip;
            h.registerBase = rootBase;
            h.errReg = saved.errReg;
            h.deferBase = saved.deferBase;
            h.silent = saved.silent;
            h.includeStackDepth = saved.includeStackDepth;
            exceptionHandlers.push_back(h);
        }
        rootBase = f.registerBase + f.function->localCount + f.function->refCount;
        frameCount++;
    }
    for (ObjClosure* closure : state->defers) deferStack.push_back(closure);
    state->defers.clear();
}

Value VM::resumeTask(ObjTask* task, bool send, Value value) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    if (state->done) JC2_THROW(RuntimeError, "task has already finished.");
    (void)send;

    ObjTask* previousTask = runningTask;
    int previousRootDepth = taskRootDepth;
    bool previousYielded = taskYielded;
    Value previousYieldValue = taskYieldValue;
    struct TaskContextRestore {
        VM* vm;
        ObjTask* task;
        int depth;
        bool yielded;
        Value yieldValue;
        ~TaskContextRestore() {
            vm->runningTask = task;
            vm->taskRootDepth = depth;
            vm->taskYielded = yielded;
            vm->taskYieldValue = yieldValue;
        }
    } restoreTaskContext{this, previousTask, previousRootDepth, previousYielded, previousYieldValue};

    taskYielded = false;
    taskYieldValue = Value::none();
    runningTask = task;
    state->running = true;
    struct RunningReset {
        TaskState* state;
        ~RunningReset() { if (state) state->running = false; }
    } runningReset{state};
    Value outcome;
    try {
        if (!state->started) {
            state->started = true;
            if (!state->closure) JC2_THROW(RuntimeError, "Task has no body.");
            Invocation inv;
            inv.fnIdx = state->closure->compiledFnIndex;
            inv.closure = state->closure;
            inv.sink.kind = ReturnSink::Kind::Value;
            state->closure = nullptr;
            int depth = pushInvocationFrame(inv);
            taskRootDepth = depth;
            outcome = run(depth);
        } else {
            restoreTaskFrames(task);
            if (!state->frames.empty()) {
                int top = static_cast<int>(state->frames.size()) - 1;
                int yreg = state->frames[top].yieldRegister;
                if (yreg >= 0) {
                    CallFrame* f = &frames[frameCount - 1];
                    registers[f->registerBase + yreg] = value;
                }
            }
            outcome = run(taskRootDepth);
        }
    } catch (const ValueException& ex) {
        state->failed = true;
        state->done = true;
        state->error = ex.val;
        state->frames.clear();
        throw;
    } catch (const Jc2Error& ex) {
        state->failed = true;
        state->done = true;
        state->error = Value(ex.what());
        state->frames.clear();
        throw;
    } catch (...) {
        state->failed = true;
        state->done = true;
        state->frames.clear();
        throw;
    }
    if (taskYielded) {
        taskYielded = false;
        return taskYieldValue;
    }
    state->done = true;
    state->result = outcome;
    state->frames.clear();
    return outcome;
}

void VM::cancelTask(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state || state->done || state->failed || state->cancelled) return;
    if (runningTask == task) {
        JC2_THROW(RuntimeError, "cannot cancel a running task from itself.");
    }
    int deferBase = static_cast<int>(deferStack.size());
    for (ObjClosure* closure : state->defers) deferStack.push_back(closure);
    state->defers.clear();
    if (!state->frames.empty()) deferBase = state->frames.front().deferBase;
    if (static_cast<size_t>(deferBase) < deferStack.size()) {
        cancelingTask = true;
        try {
            runDefersDownTo(deferBase);
        } catch (...) {
            // Cancellation unwinding suppresses further suspension.
        }
        cancelingTask = false;
    }
    state->cancelled = true;
    state->done = true;
    state->closure = nullptr;
    state->frames.clear();
    state->result = Value::none();
}

Value VM::joinTask(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    while (!state->done && !state->failed && !state->cancelled) {
        resumeTask(task, false, Value::none());
    }
    if (state->failed) throw ValueException(state->error);
    if (state->cancelled) JC2_THROW(RuntimeError, "task was cancelled.");
    return state->result;
}
Value VM::callDunder(const Value& obj, ObjClosure* method, ObjClass* ownerClass, const std::vector<Value>& args) {
    std::vector<Value> rootedArgs = args;
    std::vector<std::unique_ptr<GcValueGuard>> guards;
    for (auto& arg : rootedArgs) guards.push_back(std::make_unique<GcValueGuard>(arg));

    auto inst = obj.asInstance();
    if (method->isNative() && !method->isBytecode()) {
        helpers::nativeSelfStack.push_back(Value(inst));
        helpers::nativeClassStack.push_back(Value(ownerClass));
        pendingCallRefs.clear();
        Value result;
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            // ★ 统一调用约定：有 rest/仅关键字/kwargs 的 native 方法，把展开的位置参数收集成 list。
            bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
            if (hasRest) {
                std::vector<Value> aligned = alignArguments(static_cast<int>(rootedArgs.size()), 0, rootedArgs.data(), method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
                result = fn(aligned);
            } else {
                result = fn(rootedArgs);
            }
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
        return result;
    } else if (method->isBytecode()) {
        Invocation invocation;
        invocation.fnIdx = method->compiledFnIndex;
        invocation.closure = method;
        invocation.self = obj;
        invocation.ownerClass = Value(ownerClass);
        invocation.args = rootedArgs;
        invocation.sink = ReturnSink{};
        return invoke(invocation);
    }
    JC2_THROW(RuntimeError, "Dunder method is not callable.");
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

void VM::execInvoke(int a, int b, int kwArgc, uint32_t icIdx, bool isTailCall, int fbType, bool isPrivate, int opIp) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    if (isTailCall) closeUpvalues(currentFrame->registerBase);
    InlineCache& ic = const_cast<InlineCache&>(currentFrame->function->chunk.inlineCaches.data()[icIdx]);
    uint32_t nameIdx = ic.nameIdx;
    Value keyVal = currentFrame->function->chunk.constants.data()[nameIdx];
    
    int argc = b;
    const Value& obj = registers[currentFrame->registerBase + a];

    ObjClosure* method = nullptr;
    ObjClass* owningClass = nullptr;
    ObjClass* nativeProto = nullptr;
    BuiltinType objBt = BuiltinType::UNKNOWN;

    const std::string& methodName = keyVal.asString();

    if (hasOverrideInvoke) {
        hasOverrideInvoke = false;
        Value fv = overrideInvokeValue;
        ObjClass* owner = overrideInvokeOwner;
        overrideInvokeValue = Value::none();
        overrideInvokeOwner = nullptr;
        if (fv.isFunctionClosure()) {
            method = fv.asFunction();
            owningClass = owner;
            goto invoke_method;
        }
        registers[currentFrame->registerBase + a] = fv;
        execCall(a, b, kwArgc, a, isTailCall);
        return;
    }

    if (isPrivate) {
        // 私有派发的词法定义类：闭包定义时所在类（trait 定义的 local 方法即 trait 自身）
        ObjClass* lexical = currentFrame->closure ? currentFrame->closure->owner_class : nullptr;
        if (obj.isInstance()) {
            auto inst = obj.asInstance();
            ObjClass* owner = currentFrame->classContext.isClass() ? static_cast<ObjClass*>(currentFrame->classContext.asObj()) : nullptr;
            if (!owner) JC2_THROW(RuntimeError, "Cannot access private method outside of class context.");
            
            Value* pdv = nullptr; PropFlags pdf;
            ObjClass* foundIn = nullptr;
            if (!findPrivateMember(owner, inst, methodName, pdv, pdf, lexical, &foundIn)) {
                JC2_THROW(RuntimeError, "Private method '" + methodName + "' is not accessible on this receiver.");
            }
            Value fv = *pdv;
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = foundIn ? foundIn : owner;   // ★ 绑定到真正定义该成员的类
                goto invoke_method;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        } else if (obj.isClass()) {
            ObjClass* owner = currentFrame->classContext.isClass()
                ? static_cast<ObjClass*>(currentFrame->classContext.asObj())
                : static_cast<ObjClass*>(obj.asObj());
            
            Value* pdv = nullptr; PropFlags pdf;
            ObjClass* foundIn = nullptr;
            if (!findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), methodName, pdv, pdf, lexical, &foundIn)) {
                JC2_THROW(RuntimeError, "Private static method '" + methodName + "' is not accessible on this receiver.");
            }
            Value fv = *pdv;
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = foundIn ? foundIn : owner;
                goto invoke_method;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        }
        JC2_THROW(RuntimeError, "Cannot invoke private method on this type.");
    }

    if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
    else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
    else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
    else if (obj.isString()) objBt = BuiltinType::STRING;
    else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
    else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
    else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            if (!inst->ownHas(methodName)) {
                method = ic.cachedMethod;
                owningClass = ic.cachedClass;
                goto invoke_method;
            }
        }
    } else if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
        // ★ 读与调用必须是同一条名字解析顺序（docs/OOP_MODEL_DESIGN.md §2.1）：
        //   字典的键就是它"自己的袋子"，优先于原型成员，因此键命中时不能走原型缓存。
        bool shadowed = false;
        if (objBt == BuiltinType::DICT) {
            auto d = static_cast<ObjDict*>(obj.asObj());
            shadowed = d->keyMap.find(keyVal) != d->keyMap.end();
        }
        if (!shadowed) {
            method = ic.cachedMethod;
            owningClass = ic.cachedClass;
            goto invoke_method;
        }
    }

    // ★ 自己的袋子优先：字典的键先于原生原型
    if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            Value fv = d->values[it->second];
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall, obj);
                return;
            }
        }
    }

    if (objBt == BuiltinType::LIST) nativeProto = listProto;
    else if (objBt == BuiltinType::DICT) nativeProto = dictProto;
    else if (objBt == BuiltinType::SET) nativeProto = setProto;
    else if (objBt == BuiltinType::STRING) nativeProto = stringProto;
    else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = matrixProto;
        if (!nativeProto && obj.isTask()) nativeProto = taskProto;

    if (!method && nativeProto) {
        auto it = nativeProto->properties.find(methodName);
        if (it != nativeProto->properties.end() && !it->second.is_local) {
            Value fv = it->second.val;
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = nativeProto;
                ic.cachedBuiltinType = objBt;
                ic.cachedMethod = method;
                ic.cachedClass = owningClass;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        }
    }

    if (!method && obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        auto it = ns->fields.find(keyVal.asString());
        if (it != ns->fields.end()) {
            Value fv = *(it->second.upval->location);
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }
        }
        if (!method && namespaceProto) {
            auto pit = namespaceProto->properties.find(methodName);
            if (pit != namespaceProto->properties.end() && !pit->second.is_local &&
                pit->second.val.isFunctionClosure()) {
                method = pit->second.val.asFunction();
                owningClass = namespaceProto;
            }
        }
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            const PropertyDescriptor* pit = cls->findStatic(methodName);
            // ★ 类上只有 static 域：实例成员模板不从类上取（docs/OOP_MODEL_DESIGN.md §2.6）
            if (pit && !pit->is_local && pit->is_static) {
                Value fv = pit->val;
                if (fv.isFunctionClosure()) {
                    method = fv.asFunction();
                    owningClass = cls;
                } else {
                    registers[currentFrame->registerBase + a] = fv;
                    execCall(a, b, kwArgc, a, isTailCall);
                    return;
                }
                break;
            }
            cls = cls->parent;
        }
        if (!method && classProto) {
            auto pit = classProto->properties.find(methodName);
            if (pit != classProto->properties.end() && !pit->second.is_local &&
                pit->second.val.isFunctionClosure()) {
                method = pit->second.val.asFunction();
                owningClass = classProto;
            }
        }
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        bool foundInField = false;

        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            if (!inst->ownHas(methodName)) {
                method = ic.cachedMethod;
                owningClass = ic.cachedClass;
                goto invoke_method;
            }
        }

        const PropFlags pdesc = inst->propFlags(methodName);
        if (inst->ownHas(methodName) && !inst->propFlags(methodName).is_local) {Value fv = *inst->ownGet(methodName);
            if (fv.isFunctionClosure()) {
                method = fv.asFunction();
                owningClass = inst->classDef;
                foundInField = true;
            } else {
                registers[currentFrame->registerBase + a] = fv;
                execCall(a, b, kwArgc, a, isTailCall);
                return;
            }}


        if (!foundInField) {
            auto c = inst->classDef;
            while (c) {
                const PropertyDescriptor* cit = c->ownMember(methodName);
                if (cit && !cit->is_local && !cit->is_static && cit->val.isFunctionClosure()) {
                    method = cit->val.asFunction();
                    owningClass = c;
                    // 快照之后类上新增的成员还没落到这个实例的槽位里，查到就补一份
                    if (c == inst->classDef) inst->putToClassSlot(methodName, cit->val);
                    break;
                }
                c = c->parent;
            }
            
            if (method) {
                ic.cachedClassId = inst->classDef->classId;
                ic.cachedMethod = method;
                ic.cachedClass = owningClass;
            }

            if (!method && instanceProto) {
                auto pit = instanceProto->properties.find(methodName);
                if (pit != instanceProto->properties.end() && !pit->second.is_local &&
                    pit->second.val.isFunctionClosure()) {
                    method = pit->second.val.asFunction();
                    owningClass = instanceProto;
                }
            }

            if (!method) {
                auto [getattrMethod, owner] = findDunder(obj, "__getattr__");
                if (getattrMethod) {
                    std::vector<Value> args = { keyVal };
                    if (opIp >= 0 && getattrMethod->isBytecode()) {
                        int depth = -1;
                        if (scheduleProtocolDunder(obj, getattrMethod, owner, args, -1,
                                                   ProtocolContinuation::InvokeGetattr,
                                                   depth, opIp, -1, 1, kwArgc)) {
                            return;
                        }
                    }
                    Value fv = callDunder(obj, getattrMethod, owner, args);
                    if (fv.isFunctionClosure()) {
                        method = fv.asFunction();
                        owningClass = inst->classDef;
                    } else {
                        registers[currentFrame->registerBase + a] = fv;
                        execCall(a, b, kwArgc, a, isTailCall);
                        return;
                    }
                }
            }
        }
    }

invoke_method:
    if (!method) {
        if (fbType == 1) {
            // ★ 接收者只进隐藏通道 self，不占实参位。
            //   注意 obj 是 registers[a] 的引用，写回被调者之前必须先把它复制出来。
            Value recv = obj;
            registers[currentFrame->registerBase + a] = registers[currentFrame->registerBase + a + 1 + argc];
            execCall(a, argc, kwArgc, a, isTailCall, recv);
            return;
        }
        
        if (ic.cachedGlobalSlot == -4) {
            std::vector<Value> argsVec;
            if (kwArgc > 0) {
                ic.cachedGlobalSlot = -1;
            } else {
                argsVec.reserve(argc);
                for (int i = 0; i < argc; ++i) {
                    argsVec.push_back(registers[currentFrame->registerBase + a + 1 + i]);
                }
                pendingCallRefs.clear();
                auto& fn = std::any_cast<NativeCallable&>(ic.cachedNativeFn);
                registers[currentFrame->registerBase + a] = fn(argsVec);
                return;
            }
        }
        
        if (ic.cachedGlobalSlot >= 0) {
            if (globals[ic.cachedGlobalSlot].isFunctionClosure() || globals[ic.cachedGlobalSlot].isType() || globals[ic.cachedGlobalSlot].isClass()) {
                Value recv = obj;
                registers[currentFrame->registerBase + a] = globals[ic.cachedGlobalSlot];
                execCall(a, argc, kwArgc, a, isTailCall, recv);
                return;
            }
        } else {
            auto gIt = globalNames.find(methodName);
            if (gIt != globalNames.end() && (globals[gIt->second].isFunctionClosure() || globals[gIt->second].isType() || globals[gIt->second].isClass())) {
                ic.cachedGlobalSlot = gIt->second;
                Value recv = obj;
                registers[currentFrame->registerBase + a] = globals[gIt->second];
                execCall(a, argc, kwArgc, a, isTailCall, recv);
                return;
            }
        }

        auto nIt = nativeBuiltins.find(methodName);
        if (nIt != nativeBuiltins.end()) {
            // 显式实参的 arity 预检（错误信息与旧路径一致；关键字实参交给闭包自身检查）
            if (kwArgc == 0) {
                auto ait = builtinArity.find(methodName);
                if (ait != builtinArity.end() && !ait->second.empty() && ait->second.find(argc) == ait->second.end()) {
                    std::string expected;
                    for (auto aIt = ait->second.begin(); aIt != ait->second.end(); ++aIt) {
                        if (aIt != ait->second.begin()) expected += " or ";
                        expected += std::to_string(*aIt);
                    }
                    JC2_THROW(RuntimeError, "Function '" + methodName + "' expects " + expected + " arguments, got " + std::to_string(argc) + ".");
                }
            }

            // ★ 接收者进隐藏 self 通道，不占实参位（与上面「已物化全局」和「关键字实参」两条分支一致）。
            //   旧代码在这里把接收者 push 成第 0 个实参，于是 `cas.sin(10)`（cas 无 sin 字段，
            //   落到本兜底）会调用 sin(<namespace cas>, 10) → args[0].asFloat() 抛
            //   "Expected a real number."；而 arity 预检只数显式实参，两处口径本就矛盾。
            {
                Value closureVal = getBuiltinClosure(methodName);
                Value recv = obj;
                registers[currentFrame->registerBase + a] = closureVal;
                execCall(a, argc, kwArgc, a, isTailCall, recv);
                return;
            }
        }
        
        // 说明：这里**不做**「按类名兜底解析私有成员」的尝试。私有调用完全由编译期决定：
        // `self.name()` 只在 name 属于当前类/trait body 声明的 local 成员时才编译成
        // INVOKE_PRIVATE，因此私有解析严格遵循词法作用域。`trait Deep with LA` 的 body 在
        // LA 被组合进来之前就已编译，其中的 `self.tg()` 是普通调用，LA 的私有 `tg` 对它
        // 不可见 —— 这是词法作用域的正确结果，而不是需要兜底的缺陷（要跨层复用私有逻辑，
        // 应在声明它的 trait 自己体内调用，或把该逻辑提升为非私有成员）。
        JC2_THROW(RuntimeError, "Cannot invoke method '" + methodName + "' on this type.");
    }

    if (method->isBytecode()) {
        auto& fnDef = compiledFunctions[method->compiledFnIndex];
        
        int posArgc = argc - 2 * kwArgc;
        // ★ 帧基址与参数基址解耦（同 execCall）。
        int callerWindow = currentFrame->function
            ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
        int newBase = isTailCall ? currentFrame->registerBase
                                 : currentFrame->registerBase + callerWindow;
        int newTotalCount = fnDef->localCount + fnDef->refCount;
        PendingFrameGuard pfg(this, newBase, newTotalCount);

        int effectivePosArgc = posArgc;
        std::vector<Value> alignedArgs = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + a + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault, &effectivePosArgc);
                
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
            currentFrame->selfContext = obj;
            currentFrame->classContext = owningClass ? Value(owningClass) : Value::none();
            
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
        newFrame.returnRegister = a;
        newFrame.deferBase = static_cast<int>(deferStack.size());
        newFrame.closure = method;
        newFrame.selfContext = obj;
        newFrame.classContext = owningClass ? Value(owningClass) : Value::none();
        
        populateRefParams(newFrame, fnDef.get());
        
        if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
        profileFrameStart(&newFrame);
        frames[frameCount++] = newFrame;
    } else if (method->isNative()) {
        int posArgc = argc - 2 * kwArgc;
        std::vector<Value> args;
        
        // ★ 统一调用约定
        bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
        if (kwArgc > 0 || hasRest) {
            if (method->paramNames.empty() && method->restName.empty() && method->kwargNames.empty() && method->kwargsName.empty()) {
                JC2_THROW(TypeError, "Native method '" + methodName + "' does not support keyword arguments.");
            }
            args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + a + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
            
            for (int i = 0; i < static_cast<int>(method->minArgs()); ++i) {
                if (args[i].isUninit()) {
                    JC2_THROW(RuntimeError, "Method '" + methodName + "' requires at least " + std::to_string(method->minArgs()) + " arguments.");
                }
            }
        } else {
            args.reserve(argc);
            for (int i = 0; i < argc; ++i) {
                args.push_back(registers[currentFrame->registerBase + a + 1 + i]);
            }
        }

        int totalArgc = static_cast<int>(args.size());
        if (method->restName.empty()) {
            if (totalArgc < static_cast<int>(method->minArgs()) || totalArgc > static_cast<int>(method->maxArgs())) {
                JC2_THROW(RuntimeError, "Method '" + methodName + 
                    "' expects " + std::to_string(method->minArgs()) + " to " + 
                    std::to_string(method->maxArgs()) + " arguments, got " + 
                    std::to_string(totalArgc) + ".");
            }
        }

        method->padOptionalArgs(args);

        // ★ 原生方法的 operation factory：登记过工厂的方法，这次调用压入操作帧并由
        //   run 循环驱动；未登记的直接执行可调用体。路由依据是注册表，不是标志位。
        auto factoryIt = nativeOperationFactories.find(method);
        if (factoryIt != nativeOperationFactories.end()) {
            auto op = factoryIt->second(obj, args);
            if (op) {
                op->sinkRegister = a;
                op->resumeIp = currentFrame->ip;
                currentFrame->operation = std::move(op);
                return;
            }
        }

        helpers::nativeSelfStack.push_back(obj);
        helpers::nativeClassStack.push_back(owningClass ? Value(owningClass) : Value::none());
        pendingCallRefs.clear();
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            registers[currentFrame->registerBase + a] = fn(args);
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
    }
}

void VM::execSuperInvoke(int a, int b, int kwArgc, uint32_t nameIdx, bool isTailCall) {
    CallFrame* currentFrame = &frames[frameCount - 1];
    if (isTailCall) closeUpvalues(currentFrame->registerBase);
    const std::string& methodName = currentFrame->function->chunk.constants.data()[nameIdx].asString();
    const Value& selfVal = registers[currentFrame->registerBase + a];
    int argc = b;
    
    if (!selfVal.isInstance()) errSuperInstanceContext();
    auto inst = selfVal.asInstance();
    
    Value classVal = currentFrame->classContext;
    if (!classVal.isClass()) errSuperClassContext();
    auto currentClass = static_cast<ObjClass*>(classVal.asObj());
    auto parentClass = currentClass->parent;
    if (!parentClass) errNoParentClass();
    
    ObjClosure* method = nullptr;
    ObjClass* owningClass = nullptr;
    // ★ 生命周期钩子不在成员表里：super.init / super.finalize 取父类链上的槽位
    if (methodName == JC2_USER_INIT_NAME) {
        method = parentClass->findInitUp();
        owningClass = parentClass;
    } else if (methodName == "<finalize>") {
        method = parentClass->findFinalizeUp(&owningClass);
    } else {
        auto c = parentClass;
        while (c) {
            const PropertyDescriptor* pit = c->ownMember(methodName);
            if (pit && !pit->is_local && pit->val.isFunctionClosure()) {
                method = pit->val.asFunction();
                owningClass = c;
                break;
            }
            c = c->parent;
        }
    }
    if (!method) JC2_THROW(RuntimeError, "Parent class has no method '" + methodName + "'.");
    
    if (method->isBytecode()) {
        auto& fnDef = compiledFunctions[method->compiledFnIndex];
        
        int totalArgc = argc;
        // ★ 帧基址与参数基址解耦（同 execCall）。
        int callerWindow = currentFrame->function
            ? (currentFrame->function->localCount + currentFrame->function->refCount) : 0;
        int newBase = isTailCall ? currentFrame->registerBase
                                 : currentFrame->registerBase + callerWindow;
        int newTotalCount = fnDef->localCount + fnDef->refCount;
        PendingFrameGuard pfg(this, newBase, newTotalCount);

        if (!fnDef->restName.empty()) {
            int fixedMax = fnDef->maxArity;
            if (totalArgc < fnDef->arity) {
                JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(fnDef->arity) + " arguments.");
            }
            ObjList* restList = GcHeap::get().allocate<ObjList>();
            if (totalArgc > fixedMax) {
                int restCount = totalArgc - fixedMax;
                restList->vec.reserve(restCount);
                for (int j = 0; j < restCount; j++) {
                    restList->vec.push_back(registers[currentFrame->registerBase + a + 1 + fixedMax + j]);
                }
            }
            
            for (int i = 0; i < std::min(totalArgc, fixedMax); ++i) {
                registers[newBase + i] = registers[currentFrame->registerBase + a + 1 + i];
            }
            for (int i = totalArgc; i < fixedMax; ++i) {
                registers[newBase + i] = Value::uninit();
            }
            registers[newBase + fixedMax] = Value(restList);
        } else {
            if (totalArgc < fnDef->arity || totalArgc > fnDef->maxArity) {
                JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects " + std::to_string(fnDef->arity) + " to " + std::to_string(fnDef->maxArity) + " arguments, got " + std::to_string(totalArgc) + ".");
            }
            for (int i = 0; i < totalArgc; ++i) {
                registers[newBase + i] = registers[currentFrame->registerBase + a + 1 + i];
            }
            for (int i = totalArgc; i < fnDef->maxArity; ++i) {
                registers[newBase + i] = Value::uninit();
            }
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
            currentFrame->selfContext = Value(inst);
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
        newFrame.returnRegister = a;
        newFrame.deferBase = static_cast<int>(deferStack.size());
        newFrame.closure = method;
        newFrame.selfContext = Value(inst);
        newFrame.classContext = Value(owningClass);
        
        populateRefParams(newFrame, fnDef.get());
        
        if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
        profileFrameStart(&newFrame);
        frames[frameCount++] = newFrame;
    } else if (method->isNative()) {
        int posArgc = argc - 2 * kwArgc;
        std::vector<Value> args;
        
        // ★ 统一调用约定
        bool hasRest = !method->restName.empty() || !method->kwargNames.empty() || !method->kwargsName.empty();
        if (kwArgc > 0 || hasRest) {
            if (method->paramNames.empty() && method->restName.empty() && method->kwargNames.empty() && method->kwargsName.empty()) {
                JC2_THROW(TypeError, "Native super method '" + methodName + "' does not support keyword arguments.");
            }
            args = alignArguments(posArgc, kwArgc, &registers[currentFrame->registerBase + a + 1], method->paramNames, method->restName, method->kwargNames, method->kwargsName, Value::none(), method->kwargHasDefault);
            
            for (int i = 0; i < static_cast<int>(method->minArgs()); ++i) {
                if (args[i].isUninit()) {
                    JC2_THROW(RuntimeError, "Super method '" + methodName + "' requires at least " + std::to_string(method->minArgs()) + " arguments.");
                }
            }
        } else {
            args.reserve(argc);
            for (int i = 0; i < argc; ++i) {
                args.push_back(registers[currentFrame->registerBase + a + 1 + i]);
            }
        }

        int totalArgc = static_cast<int>(args.size());
        if (method->restName.empty()) {
            if (totalArgc < static_cast<int>(method->minArgs()) || totalArgc > static_cast<int>(method->maxArgs())) {
                JC2_THROW(RuntimeError, "Super method '" + methodName + 
                    "' expects " + std::to_string(method->minArgs()) + " to " + 
                    std::to_string(method->maxArgs()) + " arguments, got " + 
                    std::to_string(totalArgc) + ".");
            }
        }

        method->padOptionalArgs(args);

        helpers::nativeSelfStack.push_back(Value(inst));
        helpers::nativeClassStack.push_back(Value(owningClass));
        pendingCallRefs.clear();
        try {
            auto& fn = std::any_cast<NativeCallable&>(method->nativeFn);
            registers[currentFrame->registerBase + a] = fn(args);
        } catch (...) {
            helpers::nativeSelfStack.pop_back();
            helpers::nativeClassStack.pop_back();
            throw;
        }
        helpers::nativeSelfStack.pop_back();
        helpers::nativeClassStack.pop_back();
    }
}

static bool isPackageDir(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::is_directory(dir, ec) &&
           std::filesystem::is_regular_file(dir / "init.jc2", ec);
}

static std::string packagePathString(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

static ObjNamespace* packageNamespace(const Value& v) {
    if (!v.isObjType(ObjType::NAMESPACE)) return nullptr;
    return static_cast<ObjNamespace*>(v.asObj());
}

static void packageAttach(ObjNamespace* parent, const std::string& name, const Value& child) {
    auto it = parent->fields.find(name);
    if (it != parent->fields.end()) {
        Value existing = *(it->second.upval->location);
        if (existing.isObjType(ObjType::NAMESPACE) && child.isObjType(ObjType::NAMESPACE) &&
            existing.asObj() == child.asObj()) {
            return;
        }
        JC2_THROW(RuntimeError, "Package member '" + name + "' already defined by init.jc2.");
    }
    parent->setField(name, child);
}

static void mergeIncludedNamespace(ObjNamespace* target, ObjNamespace* src) {
    if (!target || !src || target == src) return;
    target->checkModify();

    // Two-phase merge: build the complete result first, then swap it in.
    // A conflict or allocation failure leaves target exactly as it was.
    auto merged = target->fields;
    for (const auto& [k, field] : src->fields) {
        Value incoming = *(field.upval->location);
        auto it = merged.find(k);
        if (it != merged.end()) {
            Value existing = *(it->second.upval->location);
            if (existing.as_bits == incoming.as_bits &&
                it->second.isConst == field.isConst) continue;
            JC2_THROW(RuntimeError, "Include conflict for member '" + k + "'.");
        }
        ObjUpVal* uv = GcHeap::get().allocate<ObjUpVal>();
        uv->closed = incoming;
        uv->location = &uv->closed;
        merged[k] = { uv, field.isConst };
    }
    target->fields.swap(merged);
    for (const auto& [k, field] : src->fields) {
        (void)field;
        target->includedFields.insert(k);
    }
}

Value VM::execPackageImport(const std::string& name) {
    const std::string cacheKey = "pkg:" + name;
    auto cached = loadedModules.find(cacheKey);
    if (cached != loadedModules.end()) return cached->second;
    if (loadingPackages.count(name)) {
        JC2_THROW(RuntimeError, "Circular package import: '" + name + "'.");
    }
    std::vector<std::string> parts;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        parts.push_back(name);
    } else {
        size_t start = 0;
        while (true) {
            size_t dot = name.find('.', start);
            parts.push_back(name.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
    }
    if (parts.empty() || parts[0].empty()) JC2_THROW(RuntimeError, "Invalid package name.");

    std::string rootResolved = helpers::safeResolveImportPath(parts[0]);
    std::filesystem::path rootDir = to_path(rootResolved);
    if (!isPackageDir(rootDir)) {
        JC2_THROW(RuntimeError, "'" + parts[0] + "' is not a package (missing init.jc2).");
    }

    loadingPackages.insert(name);
    try {
        Value rootVal = execImport(packagePathString(rootDir / "init.jc2"));
        ObjNamespace* rootNs = packageNamespace(rootVal);
        if (!rootNs) JC2_THROW(RuntimeError, "Package init did not produce a namespace.");
        rootNs->name = parts[0];
        rootNs->is_package = true;

        ObjNamespace* parent = rootNs;
        std::filesystem::path currentDir = rootDir;
        for (size_t i = 1; i < parts.size(); ++i) {
            const std::string& seg = parts[i];
            if (seg == "init") {
                JC2_THROW(RuntimeError, "Package entry 'init' is reserved and cannot be imported as a submodule.");
            }
            std::filesystem::path base = currentDir / seg;
            std::filesystem::path src = base; src += ".jc2";
            std::filesystem::path jcb = base; jcb += ".jcb";
            std::filesystem::path dll = base; dll += ".dll";
            std::error_code ec;
            bool hasSrc = std::filesystem::is_regular_file(src, ec);
            bool hasJcb = std::filesystem::is_regular_file(jcb, ec);
            bool hasDll = std::filesystem::is_regular_file(dll, ec);
            bool hasPkg = isPackageDir(base);
            if ((hasSrc && hasDll) || (hasJcb && hasDll) ||
                (hasPkg && (hasSrc || hasJcb || hasDll))) {
                JC2_THROW(RuntimeError, "Ambiguous package submodule '" + seg + "' in '" +
                                        packagePathString(currentDir) + "'.");
            }
            Value childVal;
            std::filesystem::path nextDir = currentDir;
            auto existingIt = parent->fields.find(seg);
            if (existingIt != parent->fields.end()) {
                childVal = *(existingIt->second.upval->location);
                ObjNamespace* existingNs = packageNamespace(childVal);
                if (!existingNs) {
                    JC2_THROW(RuntimeError, "Package member '" + seg + "' already defined by init.jc2.");
                }
                if (hasPkg) nextDir = base;
            } else if (hasSrc) childVal = execImport(packagePathString(src));
            else if (hasJcb) childVal = execImport(packagePathString(jcb));
            else if (hasDll) childVal = execImport(packagePathString(dll));
            else if (hasPkg) {
                childVal = execImport(packagePathString(base / "init.jc2"));
                nextDir = base;
            } else {
                JC2_THROW(RuntimeError, "Cannot find package submodule '" + seg + "' in '" +
                                        packagePathString(currentDir) + "'.");
            }
            ObjNamespace* childNs = packageNamespace(childVal);
            if (!childNs) JC2_THROW(RuntimeError, "Package submodule '" + name + "' did not produce a namespace.");
            childNs->is_package = true;
            packageAttach(parent, seg, childVal);
            parent = childNs;
            currentDir = nextDir;
        }
        loadedModules[cacheKey] = rootVal;
        loadingPackages.erase(name);
        return rootVal;
    } catch (...) {
        loadingPackages.erase(name);
        throw;
    }
}

Value VM::execImport(std::string name, bool packagePath) {
    if (packagePath) return execPackageImport(name);
    std::string displayName = from_path(to_path(name).stem());
    {
        std::string probe = helpers::safeResolveImportPath(name);
        std::error_code ec;
        if (std::filesystem::is_directory(to_path(probe), ec)) {
            if (isPackageDir(to_path(probe))) return execPackageImport(name);
            bool pathLike = name.find('/') != std::string::npos ||
                            name.find('\\') != std::string::npos ||
                            (!name.empty() && name[0] == '.');
            if (pathLike) {
                JC2_THROW(RuntimeError, "Directory '" + name + "' is not a package (missing init.jc2).");
            }
            // 裸名字可能撞到同名目录；继续找 .jc2/.jcb/.dll。
        }
    }

    // 相对导入先规范成实际文件路径，避免不同包里的 "./inner" 共用缓存键。
    if (!packagePath) {
        auto canonicalCandidate = [](const std::string& candidate) {
            std::string p = helpers::safeResolveImportPath(candidate);
            std::error_code ec;
            if (std::filesystem::is_regular_file(to_path(p), ec)) return p;
            return std::string();
        };
        std::string canonical = canonicalCandidate(name);
        if (canonical.empty()) canonical = canonicalCandidate(name + ".jc2");
        if (canonical.empty()) canonical = canonicalCandidate(name + ".jcb");
        if (canonical.empty()) canonical = canonicalCandidate(name + ".dll");
        if (!canonical.empty()) name = canonical;
    }

    std::string baseName = displayName;

    if (loadedModules.count(name)) {
        importedModules.insert(name);
        return loadedModules[name];
    }

    ObjNamespace* ns = GcHeap::get().allocate<ObjNamespace>();
    loadedModules[name] = Value(ns);
    ns->name = displayName;

    std::string resolved = "";
    
#if defined(_WIN32)
    std::string nativeExt = ".dll";
#else
    std::string nativeExt = ".so";
#endif
    std::string nativeName = name;
    if (nativeName.length() < nativeExt.length() || nativeName.substr(nativeName.length() - nativeExt.length()) != nativeExt) {
        nativeName += nativeExt;
    }

    // 1. 优先查找 <exe_dir>/lib/ 下的原生库
#if defined(_WIN32)
    wchar_t exePath[MAX_PATH];
    if (GetModuleFileNameW(NULL, exePath, MAX_PATH)) {
        std::string modPath = from_path(std::filesystem::path(exePath).parent_path() / "lib" / to_path(nativeName));
        if (std::filesystem::is_regular_file(to_path(modPath))) resolved = modPath;
    }
#else
    char exePath[4096];
    ssize_t count = readlink("/proc/self/exe", exePath, 4096);
    if (count != -1) {
        std::string modPath = from_path(std::filesystem::path(std::string(exePath, count)).parent_path() / "lib" / to_path(nativeName));
        if (std::filesystem::is_regular_file(to_path(modPath))) resolved = modPath;
    }
#endif

    // 2. 其次查找当前目录下的原生库
    if (resolved.empty()) {
        std::string localModPath = helpers::safeResolveImportPath(nativeName);
        if (std::filesystem::is_regular_file(to_path(localModPath))) resolved = localModPath;
    }

    // 3. 优先 .jc2 源码；源码存在时忽略同名 .jcb。
    std::string jc2Path = "";
    if (resolved.empty()) {
        std::string p = helpers::safeResolveImportPath(name);
        if (from_path(to_path(p).extension()) == ".jc2" && std::filesystem::is_regular_file(to_path(p))) {
            jc2Path = p;
        } else {
            p = helpers::safeResolveImportPath(name + ".jc2");
            if (std::filesystem::is_regular_file(to_path(p))) jc2Path = p;
        }
    }

    // 4. 没有源码时才用 .jcb 字节码
    std::string jcbPath = "";
    if (resolved.empty() && jc2Path.empty()) {
        std::string p = helpers::safeResolveImportPath(name);
        if (from_path(to_path(p).extension()) == ".jcb" && std::filesystem::is_regular_file(to_path(p))) {
            jcbPath = p;
        } else {
            p = helpers::safeResolveImportPath(name + ".jcb");
            if (std::filesystem::is_regular_file(to_path(p))) jcbPath = p;
        }
    }

    if (resolved.empty() && jcbPath.empty() && jc2Path.empty()) {
        loadedModules.erase(name);
        JC2_THROW(RuntimeError, "Cannot find library or module '" + name + "'.");
    }

    importedModules.insert(name);

    std::shared_ptr<CompiledFunction> modFn;
    std::string executePath;

    if (!resolved.empty()) {
        std::string ext = from_path(to_path(resolved).extension());
#if defined(_WIN32)
        HMODULE handle = LoadLibraryW(to_path(resolved).wstring().c_str());
        if (!handle) { loadedModules.erase(name); JC2_THROW(RuntimeError, "Failed to load dynamic library '" + resolved + "'."); }
        auto init_fn = (JC2_ExtensionInitFunc)GetProcAddress(handle, "jc2_extension_init");
#else
        void* handle = dlopen(resolved.c_str(), RTLD_NOW);
        if (!handle) { loadedModules.erase(name); JC2_THROW(RuntimeError, "Failed to load dynamic library '" + resolved + "': " + dlerror()); }
        auto init_fn = (JC2_ExtensionInitFunc)dlsym(handle, "jc2_extension_init");
#endif
        if (!init_fn) {
            loadedModules.erase(name);
            JC2_THROW(RuntimeError, "Dynamic library '" + resolved + "' does not export 'jc2_extension_init'.");
        }

        std::unordered_map<std::string, Value> tempGlobals;
        std::unordered_map<std::string, NativeCallable> tempNatives;
        std::unordered_map<std::string, std::set<int>> tempArity;
        std::unordered_map<std::string, std::vector<std::string>> tempParamNames;
        std::unordered_map<std::string, std::string> tempRestName;
        std::unordered_map<std::string, std::vector<std::string>> tempKwargNames;
        std::unordered_map<std::string, std::string> tempKwargsName;
        std::unordered_map<std::string, int> tempKwargDefaultCount;

        ModuleLoadContext mctx = { &tempGlobals, &tempNatives, &tempArity, &tempParamNames, &tempRestName, &tempKwargNames, &tempKwargsName, &tempKwargDefaultCount };

        size_t old_size = jc::nativeTempRefs.size();
        int res = init_fn(reinterpret_cast<JC2_VMContext>(this), &mctx, get_host_api());
        jc::nativeTempRefs.resize(old_size);
        if (res != 0) {
            loadedModules.erase(name);
            JC2_THROW(RuntimeError, "Extension initialization failed with code " + std::to_string(res));
        }

        for (const auto& kv : tempGlobals) {
            auto uv = GcHeap::get().allocate<ObjUpVal>();
            uv->closed = kv.second;
            uv->location = &uv->closed;
            ns->fields[kv.first] = { uv, true };
        }

        for (const auto& kv : tempNatives) {
            auto closure = GcHeap::get().allocate<ObjClosure>(
                std::vector<std::string>{}, std::vector<bool>{}, kv.first, nullptr
            );
            GcObjGuard closureGuard(closure);
            closure->nativeFn = std::make_any<NativeCallable>(kv.second);
            
            auto ait = tempArity.find(kv.first);
            auto pit = tempParamNames.find(kv.first);
            auto rit = tempRestName.find(kv.first);
            auto kwit = tempKwargNames.find(kv.first);
            auto kwnit = tempKwargsName.find(kv.first);
            auto kwdcit = tempKwargDefaultCount.find(kv.first);
            
            if (pit != tempParamNames.end()) {
                closure->paramNames = pit->second;
                for (size_t j = 0; j < closure->paramNames.size(); ++j) {
                    closure->isRef.push_back(false);
                }
            }
            if (rit != tempRestName.end()) closure->restName = rit->second;
            if (kwit != tempKwargNames.end()) closure->kwargNames = kwit->second;
            if (kwnit != tempKwargsName.end()) closure->kwargsName = kwnit->second;
            if (kwdcit != tempKwargDefaultCount.end()) closure->setKwargDefaultsFromCount(kwdcit->second);
            if (ait != tempArity.end() && !ait->second.empty()) {
                int minA = *ait->second.begin();
                int maxA = *ait->second.rbegin();
                if (closure->paramNames.empty()) {
                    for (int j = 0; j < maxA; ++j) {
                        closure->paramNames.push_back("_" + std::to_string(j));
                        closure->isRef.push_back(false);
                    }
                }
                for (int j = minA; j < maxA; ++j) {
                    closure->defaultValues.push_back(Value::uninit());
                }
            }

            auto uv = GcHeap::get().allocate<ObjUpVal>();
            uv->closed = Value(closure);
            uv->location = &uv->closed;
            ns->fields[kv.first] = { uv, true };
        }
        HelpRouter::ensureModuleHelp(baseName);
        return Value(ns);
    }

    if (!jcbPath.empty()) {
        try {
            modFn = BytecodeSerializer::loadJCB(jcbPath, this);
            executePath = jcbPath;
        } catch (const jc::Jc2Error& e) {
            if (e.errorClass == jc::err::IOErrorClass && (e.message == "MAGIC_MISMATCH" || e.message == "VERSION_MISMATCH")) {
                if (jc2Path.empty()) {
                    jc2Path = helpers::safeResolveImportPath(name + ".jc2");
                    if (!std::filesystem::is_regular_file(jc2Path)) {
                        loadedModules.erase(name);
                        JC2_THROW(RuntimeError, "Bytecode version mismatch and source file not found for '" + name + "'.");
                    }
                }
            } else {
                loadedModules.erase(name);
                throw;
            }
        }
    }

    if (!modFn && !jc2Path.empty()) {
      try {
        std::ifstream file(to_path(jc2Path));
        if (!file.is_open()) { loadedModules.erase(name); JC2_THROW(IOError, "Cannot read module script."); }
        std::string code, line;
        while (std::getline(file, line)) code += line + "\n";
        file.close();

        jc::Lexer lexer(code, jc2Path);
        auto tokens = lexer.tokenize();
        jc::Parser parser(tokens);
        auto ast = parser.parse();

        auto nsDecl = std::make_unique<NamespaceDecl>(Token(TokenType::IDENTIFIER, baseName, 0), std::move(ast));

        modFn = std::make_shared<CompiledFunction>();
        modFn->name = "<module " + baseName + ">";
        modFn->sourceFile = jc2Path;
        modFn->arity = 0;
        modFn->maxArity = 0;
        modFn->restName = "";

        Resolver resolver;
        resolver.resolve(nsDecl.get());

        IRGraph fnGraph;
        IRBuilder fnBuilder(&fnGraph, &compiledFunctions, nullptr, modFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
        fnBuilder.build(nsDecl.get());

        if (g_showIR) fnGraph.print("Module '" + baseName + "' Unoptimized");

        IROptimizer::optimize(&fnGraph);
        if (g_showIR) fnGraph.print("Module '" + baseName + "' Optimized");

        RegisterAllocator::allocate(&fnGraph);
        if (g_showIR) fnGraph.print("Module '" + baseName + "' Allocated");

        for (auto& target : fnBuilder.upvalueTargets) {
            if (target.isLocal && target.localNode) {
                IRNode* localNode = target.localNode;
                int upvalIdx = target.index;
                CompiledFunction* childFn = modFn.get();
                fnGraph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                    childFn->upvalues[upvalIdx].index = localNode->physicalReg;
                });
            }
        }

        modFn->localCount = Emitter::emit(&fnGraph, modFn->chunk);
        compiledFunctions.push_back(modFn);
        executePath = jc2Path;
      } catch (const jc::Jc2Error& e) {
          // ★ 模块编译失败：带上模块名与原始位置前缀。注意异常转成脚本实例时，
          // VM 会剥掉【以】"[Line " 开头的消息前缀（见 wrapException），故这里把
          // 模块名放在前面，位置信息得以保留。
          loadedModules.erase(name);
          JC2_THROW(SyntaxError, "In module '" + baseName + "', " + e.message);
      }
    }

    CallFrame newFrame;
    newFrame.function = modFn.get();
    newFrame.chunk = &modFn->chunk;
    newFrame.ip = 0;
    
    CallFrame* currentFrame = &frames[frameCount - 1];
    int newBase = currentFrame->registerBase + currentFrame->function->localCount + currentFrame->function->refCount;
    int newTotalCount = modFn->localCount + modFn->refCount;
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    newFrame.registerBase = newBase;
    newFrame.returnRegister = 0;
    newFrame.deferBase = static_cast<int>(deferStack.size());
    newFrame.closure = nullptr;
    newFrame.selfContext = Value::none();
    newFrame.classContext = Value::none();
    
    for (int i = 0; i < modFn->localCount; ++i) {
        registers[newFrame.registerBase + i] = Value::none();
    }
    
    populateRefParams(newFrame, modFn.get());
    
    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
    int targetDepth = frameCount;
    profileFrameStart(&newFrame);
    frames[frameCount++] = newFrame;

    std::string scriptDir = from_path(to_path(executePath).parent_path());
    helpers::g_scriptDirStack.push_back(scriptDir);
    includeNamespaceStack.push_back(ns);
    Value nsVal;
    try {
        nsVal = run(targetDepth);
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
        includeNamespaceStack.pop_back();
        helpers::g_scriptDirStack.pop_back();
        loadedModules.erase(name);
        throw;
    }
    includeNamespaceStack.pop_back();
    helpers::g_scriptDirStack.pop_back();

    if (!nsVal.isObjType(ObjType::NAMESPACE)) {
        loadedModules.erase(name);
        JC2_THROW(RuntimeError, "Module script must not use top-level 'return'.");
    }
    ObjNamespace* returnedNs = static_cast<ObjNamespace*>(nsVal.asObj());
    mergeIncludedNamespace(ns, returnedNs);
    ns->name = displayName;
    loadedModules[name] = Value(ns);

    HelpRouter::ensureModuleHelp(baseName);
    return Value(ns);
}

void VM::execCompileTimeImport(const std::string& name) {
    // @pkg.sub：先编译 init，再编译子模块；只用于宏/语法。
    bool dottedModule = name.find('.') != std::string::npos &&
                        name.find('/') == std::string::npos &&
                        name.find('\\') == std::string::npos &&
                        !(name.size() >= 4 && name.compare(name.size() - 4, 4, ".jc2") == 0) &&
                        !(name.size() >= 4 && name.compare(name.size() - 4, 4, ".jcb") == 0) &&
                        !(name.size() >= 4 && name.compare(name.size() - 4, 4, ".dll") == 0);
    if (dottedModule) {
        size_t firstDot = name.find('.');
        std::string root = name.substr(0, firstDot);
        std::filesystem::path dir = to_path(helpers::safeResolveImportPath(root));
        if (!isPackageDir(dir)) {
            JC2_THROW(RuntimeError, "'" + root + "' is not a package (missing init.jc2).");
        }
        execCompileTimeImport(root);
        std::string rest = name.substr(firstDot + 1);
        size_t start = 0;
        while (true) {
            size_t dot = rest.find('.', start);
            std::string seg = rest.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            std::filesystem::path base = dir / seg;
            std::filesystem::path src = base; src += ".jc2";
            std::filesystem::path jcb = base; jcb += ".jcb";
            std::error_code ec;
            if (std::filesystem::is_regular_file(src, ec)) {
                execCompileTimeImport(packagePathString(src));
                dir = base;
            } else if (std::filesystem::is_regular_file(jcb, ec)) {
                execCompileTimeImport(packagePathString(jcb));
                dir = base;
            } else if (isPackageDir(base)) {
                execCompileTimeImport(packagePathString(base / "init.jc2"));
                dir = base;
            } else {
                JC2_THROW(RuntimeError, "Cannot find compile-time submodule '" + seg + "' in '" +
                                        packagePathString(dir) + "'.");
            }
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        return;
    }
    std::string baseName = from_path(to_path(name).stem());

    if (loadedModules.count(name)) {
        return;
    }

    std::string resolved = "";
    
    resolved = helpers::safeResolveImportPath(name);
    if (isPackageDir(to_path(resolved))) {
        resolved = packagePathString(to_path(resolved) / "init.jc2");
    }
    if (!std::filesystem::is_regular_file(to_path(resolved))) {
        resolved = helpers::safeResolveImportPath(name + ".jc2");
    }

    if (resolved.empty() || !std::filesystem::is_regular_file(to_path(resolved))) {
        JC2_THROW(RuntimeError, "Cannot find compile-time module '" + name + "'.");
    }

    std::ifstream file(to_path(resolved));
    if (!file.is_open()) JC2_THROW(IOError, "Cannot read compile-time module script.");
    std::string code, line;
    while (std::getline(file, line)) code += line + "\n";
    file.close();

    jc::Lexer lexer(code, resolved);
    auto tokens = lexer.tokenize();
    jc::Parser parser(tokens, resolved);
    auto ast = parser.parse();

    auto nsDecl = std::make_unique<NamespaceDecl>(Token(TokenType::IDENTIFIER, baseName, 0), std::move(ast));

    auto modFn = std::make_shared<CompiledFunction>();
    modFn->name = "<comptime " + name + ">";
    modFn->sourceFile = resolved;
    modFn->arity = 0;
    modFn->maxArity = 0;
    modFn->restName = "";

    Resolver resolver;
    resolver.resolve(nsDecl.get());

    IRGraph fnGraph;
    IRBuilder fnBuilder(&fnGraph, &compiledFunctions, nullptr, modFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
    fnBuilder.build(nsDecl.get());

    IROptimizer::optimize(&fnGraph);
    RegisterAllocator::allocate(&fnGraph);

    for (auto& target : fnBuilder.upvalueTargets) {
        if (target.isLocal && target.localNode) {
            IRNode* localNode = target.localNode;
            int upvalIdx = target.index;
            CompiledFunction* childFn = modFn.get();
            fnGraph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                childFn->upvalues[upvalIdx].index = localNode->physicalReg;
            });
        }
    }

    modFn->localCount = Emitter::emit(&fnGraph, modFn->chunk);
    compiledFunctions.push_back(modFn);

    CallFrame newFrame;
    newFrame.function = modFn.get();
    newFrame.chunk = &modFn->chunk;
    newFrame.ip = 0;
    
    int newBase = 0;
    if (frameCount > 0) {
        CallFrame* prev = &frames[frameCount - 1];
        newBase = prev->registerBase + prev->function->localCount + prev->function->refCount;
    }
    int newTotalCount = modFn->localCount + modFn->refCount;
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    newFrame.registerBase = newBase;
    newFrame.returnRegister = 0;
    newFrame.deferBase = static_cast<int>(deferStack.size());
    newFrame.closure = nullptr;
    newFrame.selfContext = Value::none();
    newFrame.classContext = Value::none();
    
    for (int i = 0; i < modFn->localCount; ++i) {
        registers[newFrame.registerBase + i] = Value::none();
    }
    
    populateRefParams(newFrame, modFn.get());
    
    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
    
    int targetDepth = frameCount;
    profileFrameStart(&newFrame);
    frames[frameCount++] = newFrame;

    std::string scriptDir = from_path(to_path(resolved).parent_path());
    helpers::g_scriptDirStack.push_back(scriptDir);
    Value nsVal;
    try {
        nsVal = run(targetDepth);
        frames[frameCount].selfContext = Value::none();
        frames[frameCount].classContext = Value::none();
        frames[frameCount].jitReturnSlot = Value::none();
        frames[frameCount].closure = nullptr;
        frames[frameCount].refParamsBase = -1;
    } catch (ValueException& ex) {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= targetDepth) {
            exceptionHandlers.pop_back();
        }
        Value errVal = wrapException(nullptr, "Exception", ex.val);
        try { runDefersDownTo(frames[targetDepth].deferBase, &errVal); } catch (...) {}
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
        pendingCallRefs.clear();
        helpers::g_scriptDirStack.pop_back();
        throw ValueException(errVal);
    } catch (...) {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= targetDepth) {
            exceptionHandlers.pop_back();
        }
        try { runDefersDownTo(frames[targetDepth].deferBase); } catch (...) {}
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
        pendingCallRefs.clear();
        helpers::g_scriptDirStack.pop_back();
        throw;
    }
    helpers::g_scriptDirStack.pop_back();

    if (!nsVal.isObjType(ObjType::NAMESPACE)) {
        JC2_THROW(RuntimeError, "Compile-time module script must not use top-level 'return'.");
    }
    ObjNamespace* ns = static_cast<ObjNamespace*>(nsVal.asObj());
    
    for (const auto& [k, field] : ns->fields) {
        auto it = globalNames.find(k);
        if (it == globalNames.end()) {
            globalNames[k] = static_cast<uint32_t>(globals.size());
            globals.push_back(*(field.upval->location));
            globalsDataPtr = globals.data();
            if (field.isConst) constGlobals.insert(k);
            comptimeGlobals.push_back(k);
        } else {
            globals[it->second] = *(field.upval->location);
        }
    }
    
    loadedModules[name] = Value(ns);
    importedModules.insert(name);
}

bool VM::canSilentUnwind() const {
    if (exceptionHandlers.empty()) return false;
    const ExceptionHandler& h = exceptionHandlers.back();
    return h.silent && h.frameIndex == frameCount - 1;
}

bool jc::silentUnwindActive() {
    return VM::activeVM && VM::activeVM->canSilentUnwind();
}

bool VM::scheduleTaskFailureDefer(const Value& error) {
    if (!runningTask || taskFailureActive || pendingExceptionUnwind.active) return false;
    if (frameCount <= taskRootDepth) return false;
    if (deferStack.size() <= static_cast<size_t>(frames[taskRootDepth].deferBase)) return false;
    taskFailureActive = true;
    taskFailureError = error;
    return continueTaskFailureDefer();
}

bool VM::continueTaskFailureDefer() {
    if (!runningTask || !taskFailureActive) return false;
    int base = frames[taskRootDepth].deferBase;
    if (deferStack.size() <= static_cast<size_t>(base)) {
        taskFailureActive = false;
        Value err = taskFailureError;
        taskFailureError = Value::none();
        throw ValueException(err);
    }
    ObjClosure* closure = deferStack.back();
    deferStack.pop_back();
    Invocation inv;
    inv.fnIdx = closure->compiledFnIndex;
    inv.closure = closure;
    inv.sink.kind = ReturnSink::Kind::Value;
    int depth = pushInvocationFrame(inv);
    frames[depth].returnRegister = -1;
    frames[depth].failureDeferFrame = true;
    return true;
}

bool VM::scheduleExceptionDefer() {
    if (!pendingExceptionUnwind.active) return false;
    const ExceptionHandler& h = pendingExceptionUnwind.handler;
    if (deferStack.size() <= static_cast<size_t>(h.deferBase)) return false;
    ObjClosure* closure = deferStack.back();
    deferStack.pop_back();
    Invocation inv;
    inv.fnIdx = closure->compiledFnIndex;
    inv.closure = closure;
    inv.sink.kind = ReturnSink::Kind::Value;
    int depth = pushInvocationFrame(inv);
    frames[depth].returnRegister = -1;
    frames[depth].exceptionDeferFrame = true;
    return true;
}

void VM::finishExceptionUnwind() {
    if (!pendingExceptionUnwind.active) return;
    ExceptionHandler handler = pendingExceptionUnwind.handler;
    Value err = pendingExceptionUnwind.error;
    pendingExceptionUnwind.active = false;
    pendingExceptionUnwind.error = Value::none();
    while (frameCount > handler.frameIndex + 1) {
        CallFrame* f = &frames[frameCount - 1];
        profileFrameEnd(f);
        int clearBase = f->registerBase;
        int clearCount = f->function->localCount + f->function->refCount;
        for (int i = 0; i < clearCount; ++i) registers[clearBase + i] = Value::none();
        f->selfContext = Value::none();
        f->classContext = Value::none();
        f->jitReturnSlot = Value::none();
        f->closure = nullptr;
        f->refParamsBase = -1;
        f->operation.reset();
        frameCount--;
    }
    // An exception aborts any native operation that owned a continuation.
    // The popped frames may still be referenced by the fixed frame array.
    pendingCallRefs.clear();
    if (includeNamespaceStack.size() > handler.includeStackDepth) {
        includeNamespaceStack.resize(handler.includeStackDepth);
    }
    CallFrame* frame = &frames[frameCount - 1];
    // 异常展开到注册处理器的这一帧时，该帧挂起的键查找已经中断，不能再被主循环
    // 恢复执行；否则 catch 块会先把那次查找跑完，而不是执行异常处理。
    frame->operation.reset();
    frame->operationResult.reset();
    frame->ip = handler.ip;
    frame->registerBase = handler.registerBase;
    closeUpvalues(frame->registerBase + frame->function->localCount);
    registers[frame->registerBase + handler.errReg] = err;
}

bool VM::suppressDeferException(const Value& error) {
    if (!pendingExceptionUnwind.active) return false;
    int target = -1;
    for (int i = frameCount - 1; i >= 0; --i) {
        if (frames[i].exceptionDeferFrame) { target = i; break; }
    }
    if (target < 0) return false;
    Value wrapped = wrapException(nullptr, "Exception", error);
    auto inst = pendingExceptionUnwind.error.asInstance();
    auto thrown = wrapped.asInstance();
    if (inst && thrown && inst->ownHas("suppressed")) {
        Value listVal = *inst->ownGetMut("suppressed");
        if (listVal.isObjType(ObjType::LIST)) {
            static_cast<ObjList*>(listVal.asObj())->vec.push_back(wrapped);
        }
    }
    frameCount = target;
    if (scheduleExceptionDefer()) return true;
    finishExceptionUnwind();
    return true;
}

bool VM::handleExceptionUnwind(Value* errValPtr) {
    if (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= currentTargetFrameDepth) {
        auto handler = exceptionHandlers.back();
        exceptionHandlers.pop_back();
        pendingExceptionUnwind.active = true;
        pendingExceptionUnwind.error = *errValPtr;
        pendingExceptionUnwind.handler = handler;
        if (scheduleExceptionDefer()) return true;
        finishExceptionUnwind();
        return true;
    }
    return false;
}
Value VM::wrapException(ObjClass* errorClass, const char* typeName, Value val) {
    if (isExceptionInstance(val)) {
        auto inst = val.asInstance();
        if (inst->ownHas("traceback")) {Value tbVal = *inst->ownGetMut("traceback");
            if (tbVal.isString() && tbVal.asString().empty()) {
                *inst->ownGetMut("traceback") = Value(buildStackTrace());
            }}

        return val;
    }
    
    ObjClass* cls = errorClass ? errorClass : exceptionClass;
    if (!cls) return val;
    
    ObjInstance* inst = GcHeap::get().allocate<ObjInstance>();
    inst->classDef = cls;
    {
        Value instVal(inst);
        GcValueGuard guard(instVal);
        snapshotMembers(cls, instVal);   // ★ 构造快照（§2.4）
    }
    
    if (val.isString()) {
        std::string msgStr = val.asString();
        if (msgStr.find("[Line ") == 0) {
            size_t c = msgStr.find("] ");
            if (c != std::string::npos) {
                msgStr = msgStr.substr(c + 2);
                val = Value(msgStr);
            }
        }
    }
    
    // type 字段：运行时错误用类名，兜底（编译期/内部错误）用 typeName
    const char* tn = errorClass ? errorClass->name.c_str() : (typeName ? typeName : "Exception");
    inst->ownPut("type", Value(std::string(tn)), false, false);
    inst->ownPut("message", val, false, false);
    inst->ownPut("traceback", Value(buildStackTrace()), false, false);
    inst->ownPut("suppressed", Value(GcHeap::get().allocate<ObjList>()), false, false);
    
    return Value(inst);
}

std::string VM::formatException(const Value& errVal) {
    if (isExceptionInstance(errVal)) {
        auto [dunderStr, owner] = findDunder(errVal, "__str__");
        if (dunderStr) {
            try {
                return callDunder(errVal, dunderStr, owner, {}).asString();
            } catch (...) {}
        }
    }
    return errVal.isString() ? errVal.asString() : errVal.toRepr();
}

std::string VM::buildStackTrace() const {
    struct FrameLine {
        std::string text;
        std::string key;
        int count = 1;
    };
    std::vector<FrameLine> lines;
    lines.reserve(static_cast<size_t>(frameCount));

    for (int i = frameCount - 1; i >= 0; --i) {
        const CallFrame& f = frames[i];
        int line = (f.ip > 0 && f.ip <= static_cast<int>(f.chunk->lines.size())) ? f.chunk->lines[f.ip - 1] : 0;
        std::string fnName = f.function ? f.function->name : "<unknown>";
        bool isScriptFrame = (fnName == "<script>" || fnName == "<eval>");
        if (isScriptFrame) {
            std::string srcFile = f.function ? f.function->sourceFile : "";
            if (srcFile.empty()) fnName = "REPL";
            else {
                try { fnName = from_path(to_path(srcFile).filename()); }
                catch (...) { fnName = srcFile; }
            }
        }

        std::string text = "  at [Line " + std::to_string(line) + "] in " + fnName;
        if (!isScriptFrame) text += "()";
        std::string key = std::to_string(line) + "\x1f" + fnName + "\x1f" + (isScriptFrame ? "S" : "F");
        if (!lines.empty() && lines.back().key == key) {
            ++lines.back().count;
        } else {
            lines.push_back({std::move(text), std::move(key), 1});
        }
    }

    std::ostringstream oss;
    oss << jc::col(jc::Ansi::GRAY) << "\nTraceback (most recent call last):\n";
    for (const auto& line : lines) {
        oss << line.text;
        if (line.count > 1) {
            oss << " (repeated " << line.count << " times)";
        }
        oss << "\n";
    }
    oss << jc::col(jc::Ansi::RESET);
    return oss.str();
}

void VM::invalidateJIT() {
    // 只清入口指针，不清 ExecutableMemory（否则正在执行的 JIT 代码的内存会被释放）。
    // 旧内存会在重新编译时被新 shared_ptr 覆盖、延迟释放。
    osrEntryPoints.clear();
    jitEntryPoints.clear();
}

static bool isContainerValue(const Value& v) {
    if (!v.isObj()) return false;
    ObjType t = v.asObj()->type;
    return t == ObjType::LIST || t == ObjType::DICT || t == ObjType::SET ||
           t == ObjType::CLOSURE || t == ObjType::CLASS || t == ObjType::INSTANCE ||
           t == ObjType::SUPER_PROXY || t == ObjType::NAMESPACE ||
           t == ObjType::UPVALUE || t == ObjType::TYPE_DEF;
}

void VM::invalidateJITOnContainerReplace(const Value& oldVal, const Value& newVal) {
    if (isContainerValue(oldVal) || isContainerValue(newVal)) {
        invalidateJIT();
    }
}

void VM::compileForOSR(int fnIdx, int loopHeaderIp) {
    auto& fnDef = compiledFunctions[fnIdx];
    
    bool supported = true;
    for (Instruction inst : fnDef->chunk.code) {
        OpCode op = GET_OPCODE(inst);
        if (op == OpCode::TRY_BEGIN || op == OpCode::DEFER || op == OpCode::RUN_DEFERS) {
            supported = false;
            break;
        }
    }
    if (!supported) {
        osrEntryPoints[fnIdx][loopHeaderIp] = nullptr;
        return;
    }
    
    try {
        jit::HIRGraph hirGraph;
        jit::HIRBuilder hirBuilder(&hirGraph, fnDef->localCount + fnDef->refCount, jit::DeoptRegistry::get().allocateBailoutIdBase());
        jit::BytecodeToHIR converter(fnDef->chunk, hirBuilder, fnDef->localCount + fnDef->refCount);
        converter.setOSRMode(loopHeaderIp);
        converter.build();
        if (g_showHIR) {
            std::cout << "--- OSR HIR Graph (Unoptimized) ---\n";
            hirGraph.printDOT(std::cout);
        }

        // --- Mid-level Optimizations (Phase 11 & 12) ---
        jit::DeadPhiElimination(hirGraph, hirBuilder).run();
        jit::ConstantFolding(hirGraph, hirBuilder).run();
        jit::AlgebraicSimplification(hirGraph, hirBuilder).run();
        jit::LoopPromotion(hirGraph).run();
        jit::CommonSubexpressionElimination(hirGraph, hirBuilder).run();
        jit::DeadCodeElimination(hirGraph, hirBuilder).run();
        
        if (g_showHIR) {
            std::cout << "--- OSR HIR Graph (Optimized) ---\n";
            hirGraph.printDOT(std::cout);
        }

        jit::LIRGraph lirGraph;
        jit::LIRBuilder lirBuilder(&lirGraph);
        jit::GCM gcm(hirGraph, lirGraph);
        gcm.schedule();

        jit::InstructionSelector selector(gcm, hirGraph, lirGraph, lirBuilder);
        selector.select();

        jit::LivenessAnalyzer liveness(lirGraph);
        liveness.analyze();

        jit::LinearScanAllocator allocator(lirGraph, liveness);
        allocator.allocate();

        jit::MacroAssembler masm;
        jit::CodeEmitter emitter(lirGraph, masm, reinterpret_cast<void*>(jit::jc2_jit_deoptimize), reinterpret_cast<void**>(&globalsDataPtr), reinterpret_cast<void*>(jc2_jit_call_helper));
        
        emitter.emit(allocator.getStackSize(), true); // ★ Step 81: 触发 OSR Prologue
        masm.emitConstantPool();

        auto mem = std::make_shared<jit::ExecutableMemory>();
        masm.finalize(*mem);

        if (g_showMachineCode) {
            std::cout << "--- OSR Machine Code [fn=" << fnDef->name << " osrIp=" << loopHeaderIp << "] (Size: " << mem->size() << " bytes) ---\n";
            const uint8_t* code = mem->get();
            jit::disassemble(code, mem->size(), std::cout);
            std::cout << "\n";
        }

        osrCompiledCode[fnIdx][loopHeaderIp] = mem;
        osrEntryPoints[fnIdx][loopHeaderIp] = mem->get();
        if (g_profile) {
            std::cout << "[JIT] OSR Compilation successful for loop header IP: " << loopHeaderIp << "\n";
        }
    } catch (const std::exception& e) {
        if (g_profile) std::cout << "[JIT] OSR Compilation failed: " << e.what() << "\n";
        // OSR 编译失败，回退到解释器，并标记不再尝试编译
        osrEntryPoints[fnIdx][loopHeaderIp] = nullptr; 
    } catch (...) {
        if (g_profile) std::cout << "[JIT] OSR Compilation failed with unknown error.\n";
        osrEntryPoints[fnIdx][loopHeaderIp] = nullptr; 
    }
}

void VM::profileFrameStart(CallFrame* frame) {
    if (frame->function) {
        CompiledFunction* fn = const_cast<CompiledFunction*>(frame->function);
        fn->callCount++;
        if (fn->callCount == 50) {
            // 延迟收集 (Warm-up Profiling): 清除前 50 次的早期类型污染
            std::memset(fn->chunk.typeFeedback.data(), 0, fn->chunk.typeFeedback.size());
        } else if (fn->callCount >= 1000 && frame->closure) {
            int fnIdx = frame->closure->compiledFnIndex;
            // 触发 JIT 编译 (Tier 2)
            if (g_enableJit && !scriptCanSuspend && jitEntryPoints.find(fnIdx) == jitEntryPoints.end()) {
                bool supported = true;
                for (Instruction inst : fn->chunk.code) {
                    OpCode op = GET_OPCODE(inst);
                    // ★ 带 TAIL_CALL 的函数不参与 JIT：HIR 目前把 TAIL_CALL 当普通调用，
                    //   深尾递归会在宿主栈上递归，反而绕过了帧复用（解释器路径才是真 TCO）。
                    if (op == OpCode::TRY_BEGIN || op == OpCode::DEFER || op == OpCode::RUN_DEFERS || op == OpCode::TAIL_CALL ||
                        op == OpCode::YIELD || op == OpCode::SPAWN) {
                        supported = false;
                        break;
                    }
                }
                if (!supported) {
                    jitEntryPoints[fnIdx] = nullptr;
                    return;
                }
                try {
                    jit::HIRGraph hirGraph;
                    jit::HIRBuilder hirBuilder(&hirGraph, fn->localCount + fn->refCount, jit::DeoptRegistry::get().allocateBailoutIdBase());
                    jit::BytecodeToHIR converter(fn->chunk, hirBuilder, fn->localCount + fn->refCount);
                    converter.build();

                    if (g_showHIR) {
                        std::cout << "--- Tier 2 HIR Graph (Unoptimized) ---\n";
                        hirGraph.printDOT(std::cout);
                    }

                    // --- Mid-level Optimizations (Phase 11 & 12) ---
                    jit::DeadPhiElimination(hirGraph, hirBuilder).run();
                    jit::ConstantFolding(hirGraph, hirBuilder).run();
                    jit::AlgebraicSimplification(hirGraph, hirBuilder).run();
                    jit::LoopPromotion(hirGraph).run();
                    jit::CommonSubexpressionElimination(hirGraph, hirBuilder).run();
                    jit::DeadCodeElimination(hirGraph, hirBuilder).run();

                    if (g_showHIR) {
                        std::cout << "--- Tier 2 HIR Graph (Optimized) ---\n";
                        hirGraph.printDOT(std::cout);
                    }

                    jit::LIRGraph lirGraph;
                    jit::LIRBuilder lirBuilder(&lirGraph);
                    jit::GCM gcm(hirGraph, lirGraph);
                    gcm.schedule();

                    jit::InstructionSelector selector(gcm, hirGraph, lirGraph, lirBuilder);
                    selector.select();

                    jit::LivenessAnalyzer liveness(lirGraph);
                    liveness.analyze();

                    jit::LinearScanAllocator allocator(lirGraph, liveness);
                    allocator.allocate();

                    jit::MacroAssembler masm;
                    jit::CodeEmitter emitter(lirGraph, masm, reinterpret_cast<void*>(jit::jc2_jit_deoptimize), reinterpret_cast<void**>(&globalsDataPtr), reinterpret_cast<void*>(jc2_jit_call_helper));
                    
                    emitter.emit(allocator.getStackSize());
                    masm.emitConstantPool();

                    auto mem = std::make_shared<jit::ExecutableMemory>();
                    masm.finalize(*mem);

                    if (g_showMachineCode) {
                        std::cout << "--- Tier 2 Machine Code (Size: " << mem->size() << " bytes) ---\n";
                        const uint8_t* code = mem->get();
                        jit::disassemble(code, mem->size(), std::cout);
                        std::cout << "\n";
                    }

                    jitCompiledCode[fnIdx] = mem;
                    jitEntryPoints[fnIdx] = mem->get();
                    if (g_profile) std::cout << "[JIT] Tier 2 Compilation successful for function '" << fn->name << "'\n";
                } catch (const std::exception& e) {
                    if (g_profile) std::cout << "[JIT] Tier 2 Compilation failed for function '" << fn->name << "': " << e.what() << "\n";
                    // JIT 编译失败，回退到解释器，并标记不再尝试编译
                    jitEntryPoints[fnIdx] = nullptr; 
                }
            }
        }
    }

    if (!g_profile) return;
    frame->startTime = std::chrono::steady_clock::now();
    frame->childTimeMs = 0.0;
    frame->instructionCount = 0;
}

void VM::profileFrameEnd(CallFrame* frame) {
    if (!g_profile) return;
    auto endTime = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double, std::milli>(endTime - frame->startTime).count();
    std::string fnName = frame->function ? frame->function->name : "<unknown>";
    auto& record = profileData[fnName];
    record.callCount++;
    record.totalTimeMs += elapsed;
    record.selfTimeMs += (elapsed - frame->childTimeMs);
    record.instructionCount += frame->instructionCount;
    if (frameCount > 1) {
        frames[frameCount - 2].childTimeMs += elapsed;
    }
}

void VM::printProfileInfo() {
    if (!g_profile || profileData.empty()) return;
    std::cout << "\n" << jc::col(jc::Ansi::BRIGHT_CYAN) << "=== Profiler Results ===" << jc::col(jc::Ansi::RESET) << "\n";
    std::cout << std::left << std::setw(30) << "Function" 
              << std::right << std::setw(10) << "Calls" 
              << std::setw(15) << "Insts" 
              << std::setw(15) << "Total(ms)" 
              << std::setw(15) << "Self(ms)" << "\n";
    std::cout << std::string(85, '-') << "\n";
    
    std::vector<std::pair<std::string, ProfileRecord>> sortedData(profileData.begin(), profileData.end());
    std::sort(sortedData.begin(), sortedData.end(), [](const auto& a, const auto& b) {
        return a.second.selfTimeMs > b.second.selfTimeMs;
    });
    
    for (const auto& [name, record] : sortedData) {
        std::string dispName = name;
        if (dispName.length() > 28) dispName = dispName.substr(0, 25) + "...";
        std::cout << std::left << std::setw(30) << dispName 
                  << std::right << std::setw(10) << record.callCount 
                  << std::setw(15) << record.instructionCount
                  << std::setw(15) << std::fixed << std::setprecision(3) << record.totalTimeMs 
                  << std::setw(15) << std::fixed << std::setprecision(3) << record.selfTimeMs << "\n";
    }
    std::cout << std::string(85, '-') << "\n";
}

VM::VM() {
    activeVM = this;
    GcHeap::get().isInitializing = true;
    registers = new Value[MAX_REGISTERS];
    frames = new CallFrame[MAX_FRAMES];
    globalsDataPtr = globals.data();
    
    GcHeap::get().markExtraCallback = [](Obj* obj) {
        if (obj->type == ObjType::TASK) {
            auto* t = static_cast<ObjTask*>(obj);
            auto* state = static_cast<TaskState*>(t->state);
            if (!state) return;
            if (state->closure) GcHeap::get().markObj(state->closure);
            for (auto& frame : state->frames) {
                if (frame.closure) GcHeap::get().markObj(frame.closure);
                GcHeap::get().markValue(frame.selfContext);
                GcHeap::get().markValue(frame.classContext);
                GcHeap::get().markValue(frame.jitReturnSlot);
                if (frame.operation && frame.operation->mark) frame.operation->mark();
                for (auto& v : frame.registers) GcHeap::get().markValue(v);
            }
            for (ObjClosure* closure : state->defers) GcHeap::get().markObj(closure);
            GcHeap::get().markValue(state->result);
            GcHeap::get().markValue(state->error);
        }
    };

    GcHeap::get().markCallback = [this]() {
        // 每轮 GC 重建 finalize 查找缓存（见 VM.h 的 finalizerClassCache 注释）
        finalizerClassCache.clear();
        // ★ 停机时把 chunk 常量也当根：正常执行中它们由活动帧的 chunk 标记；shutdown 里
        //   清完寄存器/帧后再跑最后一轮 GC 时没有活动帧，常量引用的对象会被释放，随后
        //   compiledFunctions.clear() 析构这些 Value 就会对已释放内存 releaseObj
        //   （实测 --jit 跑整套测试偶发 0xC0000005）。停机时多标记一轮，代价可忽略。
        if (shuttingDown) {
            for (auto& fn : compiledFunctions) {
                for (auto& v : fn->chunk.constants) GcHeap::get().markValue(v);
                for (auto& ic : fn->chunk.inlineCaches) {
                    if (ic.cachedMethod) GcHeap::get().markObj(ic.cachedMethod);
                    if (ic.cachedClass) GcHeap::get().markObj(ic.cachedClass);
                }
            }
        }
        for (size_t i = 0; i < globals.size(); ++i) {
            GcHeap::get().markValue(globals[i]);
        }
        
        int maxReg = 0;
        for (int i = 0; i < frameCount; ++i) {
            CallFrame& f = frames[i];
            GcHeap::get().markValue(f.selfContext);
            GcHeap::get().markValue(f.classContext);
            GcHeap::get().markValue(f.jitReturnSlot);
            if (f.continuationOwner) GcHeap::get().markObj(f.continuationOwner);
            if (f.continuationSpread) GcHeap::get().markObj(f.continuationSpread);
            if (f.closure) GcHeap::get().markObj(f.closure);
            if (f.chunk) {
                for (auto& v : f.chunk->constants) GcHeap::get().markValue(v);
                for (auto& ic : f.chunk->inlineCaches) {
                    if (ic.cachedMethod) GcHeap::get().markObj(ic.cachedMethod);
                    if (ic.cachedClass) GcHeap::get().markObj(ic.cachedClass);
                }
            }
            
            int frameEnd = f.registerBase + f.function->localCount + f.function->refCount;
            if (frameEnd > maxReg) maxReg = frameEnd;
        }
        for (int i = 0; i < maxReg; ++i) {
            GcHeap::get().markValue(registers[i]);
        }
        
        if (pendingFrameBase >= 0 && pendingFrameCount > 0) {
            for (int i = 0; i < pendingFrameCount; ++i) {
                GcHeap::get().markValue(registers[pendingFrameBase + i]);
            }
        }
        
        ObjUpVal* uv = openUpvalues;
        while (uv) {
            GcHeap::get().markObj(uv);
            uv = uv->nextOpen;
        }
        
        for (auto& pr : pendingCallRefs) {
            GcHeap::get().markObj(pr.upval);
        }
        
        for (auto* closure : deferStack) {
            GcHeap::get().markObj(closure);
        }
        for (int i = 0; i < frameCount; ++i) {
            if (frames[i].operation && frames[i].operation->mark) frames[i].operation->mark();
        }
        if (pendingExceptionUnwind.active) {
            GcHeap::get().markValue(pendingExceptionUnwind.error);
        }
        if (taskFailureActive) GcHeap::get().markValue(taskFailureError);
        
        for (auto& [k, v] : builtinClosures) {
            GcHeap::get().markValue(v);
        }
        
        for (auto& [k, v] : builtinValues) {
            GcHeap::get().markValue(v);
        }
        if (listProto) GcHeap::get().markObj(listProto);
        if (taskProto) GcHeap::get().markObj(taskProto);
        if (dictProto) GcHeap::get().markObj(dictProto);
        if (instanceProto) GcHeap::get().markObj(instanceProto);
        if (namespaceProto) GcHeap::get().markObj(namespaceProto);
        if (classProto) GcHeap::get().markObj(classProto);
        if (setProto) GcHeap::get().markObj(setProto);
        if (stringProto) GcHeap::get().markObj(stringProto);
        if (matrixProto) GcHeap::get().markObj(matrixProto);

        for (auto& v : helpers::nativeSelfStack) GcHeap::get().markValue(v);
        for (auto& v : helpers::nativeClassStack) GcHeap::get().markValue(v);
        for (auto& v : jc::nativeTempRefs) GcHeap::get().markValue(v);

        // One-shot INVOKE override survives between the __getattr__ frame return
        // and the retried INVOKE opcode; it must be a GC root in that window.
        if (hasOverrideInvoke) {
            GcHeap::get().markValue(overrideInvokeValue);
            if (overrideInvokeOwner) GcHeap::get().markObj(overrideInvokeOwner);
        }
        
        for (auto& fn : compiledFunctions) {
            if (fn) {
                for (auto& v : fn->chunk.constants) GcHeap::get().markValue(v);
                for (auto& ic : fn->chunk.inlineCaches) {
                    if (ic.cachedMethod) GcHeap::get().markObj(ic.cachedMethod);
                    if (ic.cachedClass) GcHeap::get().markObj(ic.cachedClass);
                }
            }
        }
    };

    GcHeap::get().sweepCallback = []() {
        for (auto it = g_internedStrings.begin(); it != g_internedStrings.end(); ) {
            if (!it->second->isMarked) {
                it = g_internedStrings.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_internedTypes.begin(); it != g_internedTypes.end(); ) {
            if (!it->second->isMarked) {
                it = g_internedTypes.erase(it);
            } else {
                ++it;
            }
        }
    };

    GcHeap::get().hasFinalizerCallback = [this](Obj* obj) -> bool {
        if (obj->type != ObjType::INSTANCE) return false;
        ObjInstance* inst = static_cast<ObjInstance*>(obj);
        if (inst->is_finalized) return false;
        ObjClass* cls = inst->classDef;
        if (!cls) return false;
        // 同一类的多个不可达实例共用一次查找结果（缓存每轮 GC 重建，不会陈旧）
        bool has = false;
        auto it = finalizerClassCache.find(cls);
        if (it != finalizerClassCache.end()) {
            has = it->second;
        } else {
            has = cls->findFinalizeUp() != nullptr;
            finalizerClassCache.emplace(cls, has);
        }
        if (has) {
            inst->is_finalized = true;
            return true;
        }
        return false;
    };

    GcHeap::get().executeFinalizerCallback = [this](Obj* obj) {
        if (obj->type != ObjType::INSTANCE) return;
        ObjInstance* inst = static_cast<ObjInstance*>(obj);
        if (!inst->classDef) return;
        ObjClass* owner = nullptr;
        ObjClosure* delMethod = inst->classDef->findFinalizeUp(&owner);
        if (delMethod) {
            try {
                NonSuspendableScope scope(this, "finalize()");
                callDunder(Value(inst), delMethod, owner, {});
            } catch (const std::exception& e) {
                std::cerr << jc::col(jc::Ansi::RED) << "Exception ignored in finalize: " << e.what() << jc::col(jc::Ansi::RESET) << "\n";
            } catch (...) {
                std::cerr << jc::col(jc::Ansi::RED) << "Unknown exception ignored in finalize" << jc::col(jc::Ansi::RESET) << "\n";
            }
        }
    };

    auto makeType = [](BuiltinType bt) {
        return Value(internType({bt}));
    };
    builtinValues["any"] = makeType(BuiltinType::ANY);
    builtinValues["never"] = Value(internType({}));
    builtinValues["int"] = makeType(BuiltinType::INT);
    builtinValues["float"] = makeType(BuiltinType::FLOAT);
    builtinValues["real"] = Value(internType({BuiltinType::INT, BuiltinType::FLOAT, BuiltinType::FRACTION, BuiltinType::BOOL}));
    builtinValues["number"] = Value(internType({BuiltinType::INT, BuiltinType::FLOAT, BuiltinType::FRACTION, BuiltinType::COMPLEX, BuiltinType::BOOL}));
    builtinValues["exact"] = Value(internType({BuiltinType::INT, BuiltinType::FRACTION, BuiltinType::SYMBOLIC, BuiltinType::BOOL}));
    builtinValues["string"] = makeType(BuiltinType::STRING);
    builtinValues["bool"] = makeType(BuiltinType::BOOL);
    builtinValues["none_type"] = makeType(BuiltinType::NONE_TYPE);
    builtinValues["list"] = makeType(BuiltinType::LIST);
    builtinValues["dict"] = makeType(BuiltinType::DICT);
    builtinValues["set"] = makeType(BuiltinType::SET);
    builtinValues["fraction"] = makeType(BuiltinType::FRACTION);
    builtinValues["complex"] = makeType(BuiltinType::COMPLEX);
    builtinValues["symbolic"] = makeType(BuiltinType::SYMBOLIC);
    builtinValues["realmatrix"] = makeType(BuiltinType::REALMAT);
    builtinValues["complexmatrix"] = makeType(BuiltinType::COMPLEXMAT);
    builtinValues["symmatrix"] = makeType(BuiltinType::SYMMAT);
    builtinValues["matrix"] = Value(internType({BuiltinType::REALMAT, BuiltinType::COMPLEXMAT, BuiltinType::SYMMAT}));
    builtinValues["function"] = makeType(BuiltinType::FUNC);
    builtinValues["class_type"] = makeType(BuiltinType::CLASS);
    builtinValues["instance"] = makeType(BuiltinType::INSTANCE);
    builtinValues["namespace_type"] = makeType(BuiltinType::NAMESPACE);
    builtinValues["type"] = makeType(BuiltinType::TYPE_DEF);
    builtinValues["slice"] = makeType(BuiltinType::SLICE);
    builtinValues["task"] = makeType(BuiltinType::TASK);

    // ===== 可调用类型的转换回调（call/invoke 直接调用，不再查同名函数）=====
    {
        auto evalIfSym = [this](Value v) -> Value {
            if (v.isSymbolic() && symbolicNumericEvaluator) {
                Value evaluated = symbolicNumericEvaluator(v);
                if (!evaluated.isSymbolic()) return evaluated;
            }
            return v;
        };
        auto bind = [this](const std::string& name, std::set<int> arity, std::vector<std::string> params,
                           std::function<Value(const std::vector<Value>&)> fn,
                           std::string restName = "", std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0) {
            ObjTypeDef* td = static_cast<ObjTypeDef*>(builtinValues[name].asObj());
            td->converter = std::move(fn);
            td->converterArity = std::move(arity);
            td->converterParamNames = std::move(params);
            td->converterRestName = std::move(restName);
            td->converterKwargNames = std::move(kwargNames);
            td->converterKwargsName = std::move(kwargsName);
            td->converterKwargDefaultCount = kwargDefaultCount;
        };

        bind("int", {1}, {"x"}, [this, evalIfSym](const std::vector<Value>& args) -> Value {
            Value val = evalIfSym(args[0]);
            // 1×1 矩阵 → 取元素降维
            if (val.isObjType(ObjType::REAL_MATRIX)) {
                const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "int() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "int() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            }
            // 截断取整（向零方向）
            if (val.isObjType(ObjType::BIGINT) || val.isInt32())
                return val;
            if (val.isObjType(ObjType::FRACTION)) {
                const auto& f = static_cast<ObjFraction*>(val.asObj())->frac;
                return Value(f.getNum() / f.getDen());
            }
            if (val.isComplex()) {
                const auto& c = val.asComplex();
                if (!Tol::isEq(c.imag, 0.0))
                    JC2_THROW(TypeError, "Cannot convert complex with nonzero imaginary part to int.");
                return Value(BigInt(static_cast<int64_t>(std::trunc(c.real))));
            }
            if (val.isFloat()) {
                double v = val.asFloatRaw();
                if (!std::isfinite(v))
                    JC2_THROW(TypeError, "Cannot convert non-finite value to int.");
                return Value(BigInt(static_cast<int64_t>(std::trunc(v))));
            }
            if (val.isString()) {
                std::string s = val.asString();
                size_t start = s.find_first_not_of(" \t\r\n");
                if (start != std::string::npos) {
                    size_t end = s.find_last_not_of(" \t\r\n");
                    std::string trimmed = s.substr(start, end - start + 1);
                    int radix = 10;
                    bool neg = false;
                    size_t p = 0;
                    if (trimmed[0] == '-' || trimmed[0] == '+') {
                        neg = (trimmed[0] == '-');
                        p = 1;
                    }
                    if (trimmed.size() > p + 1 && trimmed[p] == '0') {
                        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(trimmed[p + 1])));
                        if (c == 'x') { radix = 16; p += 2; }
                        else if (c == 'b') { radix = 2; p += 2; }
                        else if (c == 'o') { radix = 8; p += 2; }
                    }
                    try {
                        if (radix != 10) {
                            std::string numPart = trimmed.substr(p);
                            if (numPart.empty()) JC2_THROW(ValueError, "empty");
                            BigInt res = BaseNum::fromString(numPart, radix).getValue();
                            return Value(neg ? -res : res);
                        }
                        return Value(BigInt(trimmed));
                    } catch (...) {}
                }
                JC2_THROW(TypeError, "Cannot parse '" + val.asString() + "' as integer.");
            }
            if (val.isSymbolic()) {
                JC2_THROW(TypeError, "Cannot convert a symbolic expression with free variables to int; substitute values first.");
            }
            return Value(val.asBigInt());
        });

        bind("float", {1}, {"x"}, [this, evalIfSym](const std::vector<Value>& args) -> Value {
            Value val = evalIfSym(args[0]);
            // 1×1 矩阵 → 取元素降维
            if (val.isObjType(ObjType::REAL_MATRIX)) {
                const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "double() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "double() only accepts a 1x1 matrix.");
                val = Value(m(0, 0));
            }
            if (val.isString()) {
                std::string s = val.asString();
                size_t start = s.find_first_not_of(" \t\r\n");
                if (start != std::string::npos) {
                    size_t end = s.find_last_not_of(" \t\r\n");
                    std::string trimmed = s.substr(start, end - start + 1);
                    int radix = 10;
                    bool neg = false;
                    size_t p = 0;
                    if (!trimmed.empty() && (trimmed[0] == '-' || trimmed[0] == '+')) {
                        neg = (trimmed[0] == '-');
                        p = 1;
                    }
                    if (trimmed.size() > p + 1 && trimmed[p] == '0') {
                        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(trimmed[p + 1])));
                        if (c == 'x') { radix = 16; p += 2; }
                        else if (c == 'b') { radix = 2; p += 2; }
                        else if (c == 'o') { radix = 8; p += 2; }
                    }
                    try {
                        if (radix != 10) {
                            std::string numPart = trimmed.substr(p);
                            if (numPart.empty()) JC2_THROW(ValueError, "empty");
                            BigInt res = BaseNum::fromString(numPart, radix).getValue();
                            double result = res.toFloat();
                            return Value(neg ? -result : result);
                        }
                        size_t parsed = 0;
                        double result = std::stod(trimmed, &parsed);
                        if (parsed == trimmed.size()) return Value(result);
                    } catch (...) {}
                }
                JC2_THROW(TypeError, "Cannot parse '" + val.asString() + "' as float.");
            }
            if (val.isComplex()) {
                const auto& c = val.asComplex();
                if (!Tol::isEq(c.imag, 0.0))
                    JC2_THROW(TypeError, "Cannot convert complex with nonzero imaginary part to double.");
                return Value(c.real);
            }
            if (val.isSymbolic()) {
                JC2_THROW(TypeError, "Cannot convert a symbolic expression with free variables to float; substitute values first.");
            }
            return Value(val.asFloat());
        });

        bind("complex", {1, 2}, {"real", "imag"}, [this, evalIfSym](const std::vector<Value>& args) -> Value {
            if (args.size() == 1) {
                Value val = evalIfSym(args[0]);
                // 1×1 矩阵 → 取元素降维
                if (val.isObjType(ObjType::REAL_MATRIX)) {
                    const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                    if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "complex() only accepts a 1x1 matrix.");
                    val = Value(m(0, 0));
                } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                    const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                    if (m.getRows() != 1 || m.getCols() != 1) JC2_THROW(TypeError, "complex() only accepts a 1x1 matrix.");
                    val = Value(m(0, 0));
                }
                if (val.isComplex())
                    return val;
                return Value(Complex(val.asFloat(), 0.0));
            }
            return Value(Complex(evalIfSym(args[0]).asFloat(), evalIfSym(args[1]).asFloat()));
        });

        bind("bool", {1}, {"x"}, [this](const std::vector<Value>& args) -> Value {
            return Value(evaluateTruthiness(args[0]));
        });

        bind("string", {1}, {"x"}, [this](const std::vector<Value>& args) -> Value {
            if (args[0].isInstance()) {
                auto [d, owner] = findDunder(args[0], DUNDER_STR);
                if (d) return callDunder(args[0], d, owner, {});
            }
            if (args[0].isString()) return args[0];
            std::ostringstream oss; oss << args[0]; return Value(oss.str());
        });

        bind("list", {}, {}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rest_list]
            const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
            ObjList* L = GcHeap::get().allocate<ObjList>(); GcObjGuard guard(L);
            for (const auto& a : items) L->vec.push_back(a);
            return Value(L);
        }, "elements");

        bind("dict", {}, {}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rest_list]
            const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
            if (items.size() % 2 != 0) JC2_THROW(RuntimeError, "dict() expects even number of arguments.");
            ObjDict* d = GcHeap::get().allocate<ObjDict>();
            GcObjGuard guard(d);
            for (size_t i = 0; i < items.size(); i += 2) {
                // 重复键按"末值生效"合并：与字面量、d[k]=v、dict+dict 的语义一致。
                // 曾经直接写 keyMap[k]=size 再 elements.push_back，键已存在时 setIndex
                // 静默早退，值却照样入表，留下一个不被索引、却被 GC 标记的死槽。
                d->set(items[i], items[i + 1]);
            }
            return Value(d);
        }, "pairs");

        bind("set", {}, {}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rest_list]
            const std::vector<Value>& items = static_cast<ObjList*>(args[0].asObj())->vec;
            ObjSet* s = GcHeap::get().allocate<ObjSet>();
            GcObjGuard guard(s);
            for (const auto& a : items) {
                s->keys.insert(a);
            }
            return Value(s);
        }, "elements");

        bind("symmatrix", {}, {"rows", "cols"}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rows, cols, rest_list]
            int r = static_cast<int>(std::round(args[0].asFloat()));
            int c = static_cast<int>(std::round(args[1].asFloat()));
            if (r <= 0 || c <= 0)
                JC2_THROW(RuntimeError, "symmatrix() dimensions must be positive.");
            const std::vector<Value>& items = static_cast<ObjList*>(args[2].asObj())->vec;
            if (items.empty())
                return Value(SymMatrix(r, c));
            int total = r * c;
            if (static_cast<int>(items.size()) != total)
                JC2_THROW(RuntimeError, "symmatrix() element count mismatch: "
                    "expected " + std::to_string(total) + ", got " +
                    std::to_string(items.size()) + ".");
            // items 按行给出；构造收存储序（列优先）
            std::vector<SymExpr> flat;
            flat.reserve(total);
            for (int col = 0; col < c; ++col)
                for (int row = 0; row < r; ++row)
                    flat.push_back(items[row * c + col].asSymbolic());
            return Value(SymMatrix(r, c, flat));
        }, "elements");

        bind("slice", {0, 1, 2, 3}, {"start", "end", "step"}, [](const std::vector<Value>& args) -> Value {
            auto checkArg = [](const Value& v, const std::string& name) -> int {
                if (v.isNone()) return ObjSlice::SLICE_NONE;
                if (!v.isNumber() && !v.isBigInt()) {
                    JC2_THROW(TypeError, "slice " + name + " must be a number or none.");
                }
                int64_t val64 = 0;
                if (v.isInt32()) {
                    val64 = v.asInt32();
                } else if (v.isFloat()) {
                    val64 = static_cast<int64_t>(std::round(v.asFloat()));
                } else {
                    try {
                        val64 = v.asBigInt().toInt64();
                    } catch (...) {
                        JC2_THROW(ValueError, "slice " + name + " absolute value exceeds 2^31-1.");
                    }
                }
                if (val64 > 2147483647LL || val64 < -2147483647LL) {
                    JC2_THROW(ValueError, "slice " + name + " absolute value exceeds 2^31-1.");
                }
                return static_cast<int>(val64);
            };
            int start = args.size() > 0 ? checkArg(args[0], "start") : ObjSlice::SLICE_NONE;
            int end = args.size() > 1 ? checkArg(args[1], "end") : ObjSlice::SLICE_NONE;
            int step = args.size() > 2 ? checkArg(args[2], "step") : ObjSlice::SLICE_NONE;
            ObjSlice* sliceObj = GcHeap::get().allocate<ObjSlice>();
            sliceObj->start = start;
            sliceObj->end = end;
            sliceObj->step = step;
            return Value(sliceObj);
        });

        bind("matrix", {}, {"rows", "cols"}, [](const std::vector<Value>& args) -> Value {
            // ★ 统一调用约定：args = [rows, cols, rest_list]
            int r = static_cast<int>(std::round(args[0].asFloat()));
            int c = static_cast<int>(std::round(args[1].asFloat()));
            if (r <= 0 || c <= 0)
                JC2_THROW(RuntimeError, "matrix() dimensions must be positive.");
            const std::vector<Value>& items = static_cast<ObjList*>(args[2].asObj())->vec;
            if (items.empty())
                return Value(RealMatrix(r, c));
            int total = r * c;
            if (static_cast<int>(items.size()) != total)
                JC2_THROW(RuntimeError, "matrix() element count mismatch: "
                    "expected " + std::to_string(total) + ", got " +
                    std::to_string(items.size()) + ".");
            bool hasSymbolic = false;
            bool hasComplex = false;
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].isSymbolic()) hasSymbolic = true;
                else if (items[i].isComplex()) hasComplex = true;
            }
            // items 按行给出；构造收存储序（列优先）
            if (hasSymbolic) {
                std::vector<SymExpr> flat;
                flat.reserve(total);
                for (int col = 0; col < c; ++col)
                    for (int row = 0; row < r; ++row)
                        flat.push_back(items[row * c + col].asSymbolic());
                return Value(SymMatrix(r, c, flat));
            }
            if (hasComplex) {
                std::vector<Complex> flat;
                flat.reserve(total);
                for (int col = 0; col < c; ++col)
                    for (int row = 0; row < r; ++row)
                        flat.push_back(items[row * c + col].asComplex());
                return Value(ComplexMatrix(r, c, flat));
            }
            std::vector<double> flat;
            flat.reserve(total);
            for (int col = 0; col < c; ++col)
                for (int row = 0; row < r; ++row)
                    flat.push_back(items[row * c + col].asFloat());
            return Value(RealMatrix(r, c, flat));
        }, "elements");
    }

    listProto = GcHeap::get().allocate<ObjClass>();
    listProto->name = "List";
    taskProto = GcHeap::get().allocate<ObjClass>();
    taskProto->name = "Task";
    dictProto = GcHeap::get().allocate<ObjClass>();
    dictProto->name = "Dict";
    setProto = GcHeap::get().allocate<ObjClass>();
    setProto->name = "Set";
    stringProto = GcHeap::get().allocate<ObjClass>();
    stringProto->name = "String";
    matrixProto = GcHeap::get().allocate<ObjClass>();
    matrixProto->name = "Matrix";
    instanceProto = GcHeap::get().allocate<ObjClass>();
    instanceProto->name = "Instance";
    namespaceProto = GcHeap::get().allocate<ObjClass>();
    namespaceProto->name = "Namespace";
    classProto = GcHeap::get().allocate<ObjClass>();
    classProto->name = "Class";

    nativeBuiltins["__dbg_reg"] = [this](const std::vector<Value>& args) -> Value {
        if (!currentDebuggerFrame) JC2_THROW(RuntimeError, "Debugger not active.");
        int reg = static_cast<int>(args[0].asFloat());
        CallFrame* frame = currentDebuggerFrame;
        int maxRegs = frame->function ? (frame->function->localCount + frame->function->refCount) : 0;
        if (reg >= 0 && reg < maxRegs) {
            int locals = frame->function ? frame->function->localCount : 0;
            return (reg < locals) ? registers[frame->registerBase + reg] : registers[frame->refParamsBase + (reg - locals)];
        }
        JC2_THROW(RuntimeError, "Register " + std::to_string(reg) + " out of bounds (0.." + std::to_string(maxRegs - 1) + ").");
    };
    builtinArity["__dbg_reg"] = {1};

    nativeBuiltins["__dbg_type_feedback"] = [this](const std::vector<Value>& args) -> Value {
        if (args.empty() || !args[0].isFunctionClosure()) JC2_THROW(TypeError, "Expected a function.");
        ObjClosure* closure = args[0].asFunction();
        if (!closure->isBytecode()) JC2_THROW(TypeError, "Expected a bytecode function.");
        auto& fnDef = compiledFunctions[closure->compiledFnIndex];
        ObjList* list = GcHeap::get().allocate<ObjList>();
        for (uint8_t fb : fnDef->chunk.typeFeedback) {
            list->vec.push_back(Value::fromInt32(fb));
        }
        return Value(list);
    };
    builtinArity["__dbg_type_feedback"] = {1};

    nativeBuiltins["__dbg_is_jitted"] = [this](const std::vector<Value>& args) -> Value {
        if (args.empty() || !args[0].isFunctionClosure()) return Value(false);
        ObjClosure* closure = args[0].asFunction();
        if (!closure->isBytecode()) return Value(false);
        return Value(getJitEntryPoint(closure->compiledFnIndex) != nullptr);
    };
    builtinArity["__dbg_is_jitted"] = {1};
}

VM::~VM() {
    delete[] registers;
    delete[] frames;
}

void VM::triggerDebugger() {
    g_autoDebug = true;
    std::cout << jc::col(jc::Ansi::BRIGHT_YELLOW) << "=== Breakpoint Hit ===" << jc::col(jc::Ansi::RESET) << "\n";
}

int VM::pushInvocationFrame(const Invocation& invocation) {
    const int fnIdx = invocation.fnIdx;
    const std::vector<Value>& args = invocation.args;
    ObjClosure* closure = invocation.closure;
    const Value explicitSelf = invocation.self;
    const Value explicitClass = invocation.ownerClass;
    auto& fnDef = compiledFunctions[fnIdx];
    CallFrame newFrame;
    newFrame.function = fnDef.get();
    newFrame.chunk = &fnDef->chunk;
    newFrame.ip = 0;
    
    int newBase = 0;
    if (frameCount > 0) {
        CallFrame* currentFrame = &frames[frameCount - 1];
        newBase = currentFrame->registerBase + currentFrame->function->localCount + currentFrame->function->refCount;
    }
    
    int newTotalCount = fnDef->localCount + fnDef->refCount;
    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    newFrame.registerBase = newBase;
    newFrame.returnRegister = (invocation.sink.kind == ReturnSink::Kind::Register)
                                  ? invocation.sink.registerIndex : -1;
    newFrame.deferBase = static_cast<int>(deferStack.size());
    newFrame.closure = closure;
    newFrame.selfContext = explicitSelf;
    newFrame.continuation = invocation.continuation;
    newFrame.continuationResumeIp = invocation.continuationResumeIp;
    newFrame.continuationResumeRegister = invocation.continuationResumeRegister;
    newFrame.continuationSign = invocation.continuationSign;
    newFrame.continuationKwArgc = invocation.continuationKwArgc;
    newFrame.continuationOwner = invocation.continuationOwner;
    newFrame.continuationSpread = invocation.continuationSpread;
    newFrame.continuationCompareOp = invocation.continuationCompareOp;
    // ★ classContext 走词法来源：调用方显式类上下文优先，否则使用闭包定义类。
    newFrame.classContext = (explicitClass.isNone() && closure && closure->owner_class)
        ? Value(closure->owner_class) : explicitClass;
    
    std::vector<Value> actualArgs = args;
    
    int totalArgc = static_cast<int>(actualArgs.size());

    if (!fnDef->restName.empty()) {
        int fixedMax = fnDef->maxArity;
        if (totalArgc < fnDef->arity) {
            int expected = closure && fnDef->arity;
            if (expected < 0) expected = 0;
            JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(expected) + " arguments.");
        }
        ObjList* restList = GcHeap::get().allocate<ObjList>();
        if (totalArgc > fixedMax) {
            int restCount = totalArgc - fixedMax;
            restList->vec.reserve(restCount);
            for (int j = 0; j < restCount; j++) {
                restList->vec.push_back(actualArgs[fixedMax + j]);
            }
        }
        
        for (int i = 0; i < std::min(totalArgc, fixedMax); ++i) {
            registers[newBase + i] = actualArgs[i];
        }
        for (int i = totalArgc; i < fixedMax; ++i) {
            registers[newBase + i] = Value::uninit();
        }
        registers[newBase + fixedMax] = Value(restList);
    } else {
        if (totalArgc < fnDef->arity || totalArgc > fnDef->maxArity) {
            int expMin = closure && fnDef->arity;
            int expMax = closure && fnDef->maxArity;
            if (expMin < 0) expMin = 0;
            if (expMax < 0) expMax = 0;
            int gotArgs = closure && totalArgc;
            if (gotArgs < 0) gotArgs = 0;
            JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects " + std::to_string(expMin) + " to " + std::to_string(expMax) + " arguments, got " + std::to_string(gotArgs) + ".");
        }
        for (int i = 0; i < totalArgc; ++i) {
            registers[newBase + i] = actualArgs[i];
        }
        for (int i = totalArgc; i < fnDef->maxArity; ++i) {
            registers[newBase + i] = Value::uninit();
        }
    }

    int paramSlotCount = fnDef->maxArity + (fnDef->restName.empty() ? 0 : 1) + static_cast<int>(fnDef->kwargNames.size()) + (fnDef->kwargsName.empty() ? 0 : 1);
            for (int i = paramSlotCount; i < fnDef->localCount; ++i) {
        registers[newBase + i] = Value::none();
    }
    
    populateRefParams(newFrame, fnDef.get());
    
    profileFrameStart(&newFrame);
    frames[frameCount++] = newFrame;
    return frameCount - 1;
}

Value VM::invoke(const Invocation& invocation) {
    const int fnIdx = invocation.fnIdx;
    auto& fnDef = compiledFunctions[fnIdx];
    const int targetDepth = pushInvocationFrame(invocation);
    const int newBase = frames[targetDepth].registerBase;

    if (!scriptCanSuspend && runningTask == mainTaskRef && jitEntryPoints.count(fnIdx) && jitEntryPoints[fnIdx] != nullptr) {
        typedef uint64_t (*JitFunc)(Value*);
        JitFunc func = reinterpret_cast<JitFunc>(jitEntryPoints[fnIdx]);
        jit::g_jc2_jit_deoptimized = false;
        uint64_t retBits = func(&registers[newBase]);
        if (jit::g_jc2_jit_deoptimized) {
            jit::g_jc2_jit_deoptimized = false;
            // 去优化：状态已由 jc2_jit_deoptimize 恢复，直接继续解释执行
            jitEntryPoints[fnIdx] = nullptr;
            jitCompiledCode.erase(fnIdx);
            fnDef->callCount = 0;
            if (jit::g_jit_pending_exception) {
                jit::g_jit_pending_exception = 0;
                Value exVal = jit_exception_value;
                jit_exception_value = Value::none();
                throw ValueException(exVal);
            }
            // Fall through to run() below
        } else {
            Value retVal = Value::fromRawBits(retBits);
                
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
                
            return retVal;
        }
    }

    try {
        return run(targetDepth);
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

Value VM::callVMFunction(int fnIdx, const std::vector<Value>& args, ObjClosure* closure, Value explicitSelf, Value explicitClass) {
    Invocation invocation;
    invocation.fnIdx = fnIdx;
    invocation.closure = closure;
    invocation.self = explicitSelf;
    invocation.ownerClass = explicitClass;
    invocation.args = args;
    invocation.sink = ReturnSink{};
    return invoke(invocation);
}

// ============================================================================
// 可恢复的字典键查找
//
// 四个阶段：算哈希、扫描桶、比较候选、完成动作。用户的 __hash__ / __eq__ 需要
// 脚本执行时返回 Suspend，由主循环压入普通字节码帧；结果经 operationResult 回灌。
// 候选比较一旦跨越回调（表版本可能改变），就改为按元素下标线性推进，绝不重跑
// 已经比较过的候选——否则回调里修改同一个字典会出现无限重入。
// ============================================================================
struct VM::KeyLookup {
    enum class Phase { Hash, HashResume, Scan, Equal, EqualResume, Advance };

    VM* vm = nullptr;
    LookupContainer kind = LookupContainer::Dict;
    Value container;
    Value key;
    Value value;          // 插入模式下要写入的值；集合模式不使用
    LookupMode mode = LookupMode::Find;
    Phase phase = Phase::Hash;
    bool noThrow = false;
    bool linear = false;  // 表版本变过之后按下标推进
    size_t idx = 0;       // 当前候选的元素下标
    uint64_t hash = 0;
    uint64_t version = 0;
    KeyTable::Iterator it;

    KeyLookup(VM* v, LookupContainer k, Value c, Value keyVal, Value writeVal, LookupMode m, bool nt)
        : vm(v), kind(k), container(std::move(c)), key(std::move(keyVal)),
          value(std::move(writeVal)), mode(m), noThrow(nt) {}

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(container);
        heap.markValue(key);
        heap.markValue(value);
    }

    KeyTable& table() const {
        if (kind == LookupContainer::Set) return static_cast<ObjSet*>(container.asObj())->keys;
        return static_cast<ObjDict*>(container.asObj())->keyMap;
    }
    ObjDict* dict() const { return static_cast<ObjDict*>(container.asObj()); }
    ObjSet* set() const { return static_cast<ObjSet*>(container.asObj()); }

    Step suspend(const Value& receiver, const char* method, std::vector<Value> args) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = std::move(args);
        return s;
    }
    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step finishFound() {
        if (kind == LookupContainer::Set) {
            ObjSet* s = set();
            if (mode == LookupMode::Find || mode == LookupMode::Has) return done(Value(true));
            if (mode == LookupMode::Get) return done(Value::uninit());
            s->checkModify();
            if (mode == LookupMode::Erase || mode == LookupMode::Discard) {
                s->keys.eraseElement(idx);
                s->keys.compactIfNeeded();
            }
            return done(container);
        }
        ObjDict* d = dict();
        if (mode == LookupMode::Find || mode == LookupMode::Get) return done(d->values[idx]);
        if (mode == LookupMode::Has) return done(Value(true));
        if (mode == LookupMode::Erase || mode == LookupMode::Discard) {
            Value old = d->values[idx];
            d->checkModify();
            d->keyMap.eraseElement(idx);
            return done(old);
        }
        d->checkModify();
        vm->invalidateJITOnContainerReplace(d->values[idx], value);
        d->values[idx] = value;
        d->keyMap.compactIfNeeded();
        return done(value);
    }

    Step finishMissing() {
        if (kind == LookupContainer::Set) {
            ObjSet* s = set();
            if (mode == LookupMode::Find || mode == LookupMode::Has) return done(Value(false));
            if (mode == LookupMode::Get) return done(Value::uninit());
            s->checkModify();
            if (mode == LookupMode::Erase) {
                if (noThrow) return done(Value::uninit());
                JC2_THROW(RuntimeError, "Element " + key.toRepr() + " not found in Set.");
            }
            if (mode == LookupMode::Discard) return done(container);
            s->keys.appendHashed(key, hash);
            s->keys.compactIfNeeded();
            return done(container);
        }
        ObjDict* d = dict();
        if (mode == LookupMode::Insert) {
            vm->invalidateJITOnContainerReplace(Value::none(), value);
            d->appendWithHash(key, value, hash);
            d->keyMap.compactIfNeeded();
            return done(value);
        }
        if (mode == LookupMode::Has) return done(Value(false));
        if (mode == LookupMode::Get) return done(Value::uninit());
        if (mode == LookupMode::Discard) return done(container);
        if (noThrow) return done(Value::uninit());
        JC2_THROW(RuntimeError, "Key '" + key.toRepr() + "' not found.");
    }

    bool advanceCandidate() {
        if (linear) {
            for (size_t i = idx + 1; i < table().storageSize(); ++i) {
                if (!table().isAlive(i)) continue;
                idx = i;
                return true;
            }
            return false;
        }
        it = table().nextHashed(it, hash);
        if (it.atEnd) return false;
        idx = it.second;
        return true;
    }

    Step resume(Value input) {
        for (;;) {
            switch (phase) {
            case Phase::Hash: {
                auto [method, owner] = vm->findDunder(key, "__hash__");
                (void)owner;
                if (method) {
                    phase = Phase::HashResume;
                    return suspend(key, "__hash__", {});
                }
                hash = static_cast<uint64_t>(ValueHasher{}(key));
                phase = Phase::Scan;
                break;
            }
            case Phase::HashResume: {
                size_t h = 0;
                if (hashFromDunderResult(input, h)) {
                    hash = h;
                } else if (key.isInstance() && key.asInstance()->is_frozen) {
                    hash = frozenInstanceHash(key.asInstance());
                } else {
                    errUnhashable();
                }
                phase = Phase::Scan;
                break;
            }
            case Phase::Scan: {
                it = table().findHashed(hash);
                version = table().version();
                if (it.atEnd) return finishMissing();
                idx = it.second;
                phase = Phase::Equal;
                break;
            }
            case Phase::Equal: {
                Value candidate = table().keyAt(idx);
                if (key.isInstance()) {
                    auto [method, owner] = vm->findDunder(key, "__eq__");
                    (void)owner;
                    if (method) {
                        phase = Phase::EqualResume;
                        return suspend(key, "__eq__", {candidate});
                    }
                }
                if (candidate.isInstance()) {
                    auto [method, owner] = vm->findDunder(candidate, "__eq__");
                    (void)owner;
                    if (method) {
                        phase = Phase::EqualResume;
                        return suspend(candidate, "__eq__", {key});
                    }
                }
                if (Value::equals(key, candidate)) return finishFound();
                phase = Phase::Advance;
                break;
            }
            case Phase::EqualResume: {
                // 与 Value::equals 同一口径：__eq__ 返回值按真值判定（__bool__ 仍同步）。
                bool equal = input.truthy();
                if (version != table().version()) {
                    linear = true;   // 表变过：丢弃本次比较，从下一个下标重新开始
                    phase = Phase::Advance;
                    break;
                }
                if (equal) return finishFound();
                phase = Phase::Advance;
                break;
            }
            case Phase::Advance: {
                if (!advanceCandidate()) return finishMissing();
                phase = Phase::Equal;
                break;
            }
            }
        }
    }
};

bool VM::lookupNeedsContinuation(LookupContainer kind, const Value& container, const Value& key) const {
    if (key.isInstance()) return true;
    const KeyTable& t = (kind == LookupContainer::Set)
        ? static_cast<ObjSet*>(container.asObj())->keys
        : static_cast<ObjDict*>(container.asObj())->keyMap;
    return t.hasInstanceKeys();
}

void VM::startKeyLookupFrame(CallFrame* frame, LookupContainer kind, const Value& container,
                             const Value& key, const Value& value, LookupMode mode,
                             bool noThrow, int sinkRegister, int resumeIp) {
    auto lookup = std::make_shared<KeyLookup>(this, kind, container, key, value, mode, noThrow);
    auto op = std::make_shared<Continuation>();
    op->resume = [lookup](Value input) { return lookup->resume(std::move(input)); };
    op->mark = [lookup]() { lookup->mark(); };
    op->sinkRegister = sinkRegister;
    op->resumeIp = resumeIp;
    frame->operation = std::move(op);
}

void VM::registerSetMethodOperation(ObjClosure* closure, LookupMode mode) {
    nativeOperationFactories[closure] = [this, mode](const Value& self, const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
        if (!self.isObjType(ObjType::SET) || args.size() != 1) return nullptr;
        if (!lookupNeedsContinuation(LookupContainer::Set, self, args[0])) return nullptr;
        auto lookup = std::make_shared<KeyLookup>(this, LookupContainer::Set, self, args[0], Value::none(), mode, false);
        auto op = std::make_shared<Continuation>();
        op->resume = [lookup](Value input) { return lookup->resume(std::move(input)); };
        op->mark = [lookup]() { lookup->mark(); };
        return op;
    };
}

void VM::deliverToOperationOwner(const Value& result) {
    if (frameCount > 0 && frames[frameCount - 1].operation) {
        frames[frameCount - 1].operationResult = result;
    }
}

// ============================================================================
// 可恢复的协议调用：len / str / print
//
// 与键查找同一套挂起机制。len 与 str 只挂起一次；print 逐个参数挂起，等全部
// __str__ 完成后再一次性输出，避免边算边写导致半行输出。
// ============================================================================
struct VM::ProtocolCall {
    VM* vm = nullptr;
    ProtocolKind kind = ProtocolKind::Len;
    Value target;                  // Len / Str 的参数
    std::vector<Value> items;      // Print 的原始参数
    std::vector<Value> rendered;   // Print/Format 已完成的片段（原始值或 __str__ 的结果）
    std::string formatText;        // Format 的格式串
    size_t index = 0;
    bool awaiting = false;
    std::string sep = " ";
    std::string end = "\n";

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        for (auto& v : items) heap.markValue(v);
        for (auto& v : rendered) heap.markValue(v);
    }

    Step suspend(const Value& receiver, const char* method) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        return s;
    }
    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        if (kind == ProtocolKind::Len || kind == ProtocolKind::Str) {
            if (awaiting) return done(input);
            auto [method, owner] = vm->findDunder(target, kind == ProtocolKind::Len ? "__len__" : "__str__");
            if (!method) return done(Value::none());
            if (!method->isBytecode()) return done(vm->callDunder(target, method, owner, {}));
            awaiting = true;
            return suspend(target, kind == ProtocolKind::Len ? "__len__" : "__str__");
        }
        if (awaiting) {
            rendered.push_back(input);
            awaiting = false;
        }
        for (;;) {
            if (index >= items.size()) {
                if (kind == ProtocolKind::Format) {
                    auto* list = GcHeap::get().allocate<ObjList>();
                    GcObjGuard guard(list);
                    list->vec = rendered;
                    auto formatIt = vm->nativeBuiltins.find("format");
                    if (formatIt == vm->nativeBuiltins.end()) return done(Value::none());
                    return done(formatIt->second({Value(formatText), Value(list)}));
                }
                for (size_t i = 0; i < rendered.size(); ++i) {
                    if (i > 0) std::cout << sep;
                    std::cout << rendered[i];
                }
                std::cout << end << std::flush;
                return done(Value::none());
            }
            Value v = items[index++];
            if (v.isInstance()) {
                auto [method, owner] = vm->findDunder(v, "__str__");
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(v, "__str__");
                    }
                    // 原生 __str__ 无需挂起，直接求值并沿用其结果。
                    rendered.push_back(vm->callDunder(v, method, owner, {}));
                    continue;
                }
            }
            rendered.push_back(v);
        }
    }
};

std::shared_ptr<Continuation> VM::makeProtocolOperation(ProtocolKind kind, std::vector<Value> items,
                                                         std::string sep, std::string end) {
    bool needed = false;
    if (kind == ProtocolKind::Len || kind == ProtocolKind::Str) {
        if (items.size() != 1 || !items[0].isInstance()) return nullptr;
        auto [method, owner] = findDunder(items[0], kind == ProtocolKind::Len ? "__len__" : "__str__");
        (void)owner;
        if (!method) return nullptr;
        needed = true;
    } else {
        for (auto& v : items) {
            if (!v.isInstance()) continue;
            auto [method, owner] = findDunder(v, "__str__");
            (void)owner;
            if (method) { needed = true; break; }
        }
        if (!needed) return nullptr;
    }
    auto call = std::make_shared<ProtocolCall>();
    call->vm = this;
    call->kind = kind;
    call->sep = std::move(sep);
    call->end = std::move(end);
    if (kind == ProtocolKind::Print) call->items = std::move(items);
    else call->target = items[0];
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

struct VM::DunderCall {
    VM* vm = nullptr;
    Value target;
    std::string methodName;
    std::vector<Value> args;
    bool awaiting = false;
    int postprocess = 0;   // 1 = __hash__ 结果按顶层哈希器归一

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        for (auto& v : args) heap.markValue(v);
    }

    Value applyPostprocess(Value v) {
        if (postprocess == 1) {
            size_t h = 0;
            if (hashFromDunderResult(v, h)) return Value(BigInt(static_cast<int64_t>(h)));
        } else if (postprocess == 2) {
            if (v.isString()) return v;
            return Value(v.toString());
        }
        return v;
    }

    Step resume(Value input) {
        Step step;
        if (awaiting) {
            step.kind = StepKind::Done;
            step.value = applyPostprocess(std::move(input));
            return step;
        }
        auto [method, owner] = vm->findDunder(target, methodName);
        if (!method) {
            step.kind = StepKind::Done;
            step.value = Value::none();
            return step;
        }
        if (!method->isBytecode()) {
            step.kind = StepKind::Done;
            step.value = applyPostprocess(vm->callDunder(target, method, owner, args));
            return step;
        }
        awaiting = true;
        step.kind = StepKind::Suspend;
        step.receiver = target;
        step.method = methodName;
        step.args = args;
        return step;
    }
};

std::shared_ptr<Continuation> VM::makeDunderOperation(const Value& target, const std::string& method, std::vector<Value> args, int postprocess) {
    if (!target.isInstance()) return nullptr;
    auto [found, owner] = findDunder(target, method);
    (void)owner;
    if (!found) return nullptr;
    auto call = std::make_shared<DunderCall>();
    call->vm = this;
    call->target = target;
    call->methodName = method;
    call->args = std::move(args);
    call->postprocess = postprocess;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

std::shared_ptr<Continuation> VM::makeFormatOperation(const std::string& fmt, std::vector<Value> items) {
    bool needed = false;
    for (auto& v : items) {
        if (!v.isInstance()) continue;
        auto [method, owner] = findDunder(v, "__str__");
        (void)owner;
        if (method) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ProtocolCall>();
    call->vm = this;
    call->kind = ProtocolKind::Format;
    call->formatText = fmt;
    call->items = std::move(items);
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

struct VM::IterCollect {
    VM* vm = nullptr;
    Value target;
    bool toSet = false;
    int stage = 0;              // 0 初始 / 1 等 __iter__ / 2 等 __next__ / 3 插入集合
    bool awaiting = false;
    Value iter;
    std::vector<Value> collected;
    Value container;
    std::shared_ptr<KeyLookup> lookup;
    size_t index = 0;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        heap.markValue(iter);
        heap.markValue(container);
        for (auto& v : collected) heap.markValue(v);
        if (lookup) lookup->mark();
    }

    Step suspend(const Value& receiver, const char* method) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        return s;
    }
    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step beginInsert() {
        while (index < collected.size()) {
            lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Set, container, collected[index],
                                                 Value::none(), LookupMode::Insert, false);
            Step s = lookup->resume(Value::none());
            if (s.kind == StepKind::Done) { lookup.reset(); ++index; continue; }
            return s;
        }
        return done(container);
    }

    Step finish() {
        if (!toSet) {
            auto* list = GcHeap::get().allocate<ObjList>();
            GcObjGuard guard(list);
            list->vec = collected;
            return done(Value(list));
        }
        auto* set = GcHeap::get().allocate<ObjSet>();
        container = Value(set);
        stage = 3;
        index = 0;
        return beginInsert();
    }

    Step resume(Value input) {
        if (stage == 0) {
            if (target.isObjType(ObjType::LIST) && toSet) {
                collected = static_cast<ObjList*>(target.asObj())->vec;
                return finish();
            }
            stage = 1;
            awaiting = true;
            return suspend(target, "__iter__");
        }
        if (stage == 3) {
            Step s = lookup->resume(std::move(input));
            if (s.kind == StepKind::Done) {
                lookup.reset();
                ++index;
                return beginInsert();
            }
            return s;
        }
        awaiting = false;
        if (stage == 1) {
            iter = std::move(input);
            if (!iter.isInstance()) return finish();
            auto* inst = iter.asInstance();
            if (inst->c_nativeNext) {
                while (true) {
                    Value nextVal = inst->c_nativeNext(inst);
                    if (nextVal.isUninit()) break;
                    collected.push_back(nextVal);
                }
                return finish();
            }
            stage = 2;
            awaiting = true;
            return suspend(iter, "__next__");
        }
        if (input.isNone()) return finish();
        collected.push_back(input);
        awaiting = true;
        return suspend(iter, "__next__");
    }
};

std::shared_ptr<Continuation> VM::makeIterCollectOperation(const Value& target, bool toSet) {
    if (target.isInstance()) {
        auto [method, owner] = findDunder(target, "__iter__");
        (void)owner;
        if (!method) return nullptr;
    } else if (toSet && target.isObjType(ObjType::LIST)) {
        bool hasInstance = false;
        for (auto& v : static_cast<ObjList*>(target.asObj())->vec) {
            if (v.isInstance()) { hasInstance = true; break; }
        }
        if (!hasInstance) return nullptr;
    } else {
        return nullptr;
    }
    auto call = std::make_shared<IterCollect>();
    call->vm = this;
    call->target = target;
    call->toSet = toSet;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}
struct VM::ToArrayOp {
    VM* vm = nullptr;
    Value target;
    std::shared_ptr<Continuation> inner;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(target);
        if (inner && inner->mark) inner->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        if (!inner) inner = vm->makeIterCollectOperation(target, false);
        Step s = inner->resume(std::move(input));
        if (s.kind != StepKind::Done) return s;
        inner.reset();
        auto* L = static_cast<ObjList*>(s.value.asObj());
        std::vector<double> flat;
        flat.reserve(L->vec.size());
        for (auto& v : L->vec) flat.push_back(v.asFloat());
        return done(Value(RealMatrix(1, static_cast<int>(flat.size()), flat)));
    }
};

std::shared_ptr<Continuation> VM::makeToArrayOperation(const Value& target) {
    if (!target.isInstance()) return nullptr;
    auto [method, owner] = findDunder(target, "__iter__");
    (void)owner;
    if (!method || !method->isBytecode()) return nullptr;
    auto call = std::make_shared<ToArrayOp>();
    call->vm = this;
    call->target = target;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

struct VM::ApplyOp {
    VM* vm = nullptr;
    Value self;
    Value f;
    std::vector<Value> unpacked;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(self);
        heap.markValue(f);
        for (auto& v : unpacked) heap.markValue(v);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    bool spread() {
        if (self.isObjType(ObjType::LIST)) {
            for (auto& e : static_cast<ObjList*>(self.asObj())->vec) unpacked.push_back(e);
            return true;
        }
        if (self.isObjType(ObjType::SET)) {
            for (const auto& e : static_cast<ObjSet*>(self.asObj())->entries()) unpacked.push_back(e);
            return true;
        }
        if (self.isObjType(ObjType::REAL_MATRIX)) {
            auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
            for (int c = 0; c < m.getCols(); ++c) unpacked.push_back(Value(m.getCol(c)));
            return true;
        }
        if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
            auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
            for (int c = 0; c < m.getCols(); ++c) unpacked.push_back(Value(m.getCol(c)));
            return true;
        }
        return false;
    }

    Step resume(Value input) {
        if (awaiting) return done(std::move(input));
        if (!spread()) JC2_THROW(TypeError, "apply() expects a list, set, or matrix.");
        Step s;
        s.kind = StepKind::Suspend;
        s.callee = f.asFunction();
        s.args = unpacked;
        awaiting = true;
        return s;
    }
};

std::shared_ptr<Continuation> VM::makeApplyOperation(const Value& self, const std::vector<Value>& args) {
    if (args.size() != 1 || !args[0].isFunctionClosure()) return nullptr;
    auto fn = args[0].asFunction();
    if (!fn->isBytecode()) return nullptr;
    if (!self.isObjType(ObjType::LIST) && !self.isObjType(ObjType::SET)
        && !self.isObjType(ObjType::REAL_MATRIX) && !self.isObjType(ObjType::COMPLEX_MATRIX)) {
        return nullptr;
    }
    auto call = std::make_shared<ApplyOp>();
    call->vm = this;
    call->self = self;
    call->f = args[0];
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerApplyOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) {
        return makeApplyOperation(self, args);
    };
}

struct VM::DictMemberOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 has / 1 get / 2 add / 3 pop / 4 remove
    Value self;
    Value key;
    Value valueArg;
    Value defaultVal;
    std::shared_ptr<KeyLookup> lookup;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(self);
        heap.markValue(key);
        heap.markValue(valueArg);
        heap.markValue(defaultVal);
        if (lookup) lookup->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        if (!lookup) {
            LookupMode mode = LookupMode::Has;
            if (kind == 1) mode = LookupMode::Get;
            else if (kind == 2) mode = LookupMode::Insert;
            else if (kind >= 3) mode = LookupMode::Erase;
            lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, self, key, valueArg, mode, kind == 1);
        }
        Step s = lookup->resume(std::move(input));
        if (s.kind != StepKind::Done) return s;
        Value out = std::move(s.value);
        if (kind == 1) {
            if (out.isUninit()) out = defaultVal;
        } else if (kind == 2 || kind == 4) {
            out = self;
        }
        return done(out);
    }
};

std::shared_ptr<Continuation> VM::makeDictMemberOperation(int kind, const Value& self, const std::vector<Value>& args) {
    if (!self.isObjType(ObjType::DICT) || args.empty()) return nullptr;
    const Value& key = args[0];
    if (!lookupNeedsContinuation(LookupContainer::Dict, self, key)) return nullptr;
    auto call = std::make_shared<DictMemberOp>();
    call->vm = this;
    call->kind = kind;
    call->self = self;
    call->key = key;
    if (kind == 2 && args.size() > 1) call->valueArg = args[1];
    if (kind == 1 && args.size() > 1 && !args[1].isUninit()) call->defaultVal = args[1];
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerDictMemberOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        return makeDictMemberOperation(kind, self, args);
    };
}
struct VM::ContainerInsertOp {
    VM* vm = nullptr;
    bool isSet = true;
    Value container;
    std::vector<Value> keys;
    std::vector<Value> values;
    size_t index = 0;
    std::shared_ptr<KeyLookup> lookup;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(container);
        for (auto& k : keys) heap.markValue(k);
        for (auto& v : values) heap.markValue(v);
        if (lookup) lookup->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        for (;;) {
            if (lookup) {
                Step s = lookup->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                lookup.reset();
                ++index;
                input = Value::none();
            }
            if (index >= keys.size()) return done(Value::none());
            Value writeVal = isSet ? Value::none() : values[index];
            lookup = std::make_shared<KeyLookup>(vm, isSet ? LookupContainer::Set : LookupContainer::Dict,
                                                 container, keys[index], writeVal,
                                                 LookupMode::Insert, false);
            Step s = lookup->resume(Value::none());
            if (s.kind != StepKind::Done) return s;
            lookup.reset();
            ++index;
        }
    }
};

std::shared_ptr<Continuation> VM::makeContainerInsertOperation(bool isSet, const Value& container,
                                                               std::vector<Value> keys, std::vector<Value> values) {
    if (keys.empty()) return nullptr;
    bool needed = false;
    for (auto& k : keys) {
        if (lookupNeedsContinuation(isSet ? LookupContainer::Set : LookupContainer::Dict, container, k)) {
            needed = true;
            break;
        }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ContainerInsertOp>();
    call->vm = this;
    call->isSet = isSet;
    call->container = container;
    call->keys = std::move(keys);
    call->values = std::move(values);
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->resume(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}
struct VM::ListContainsOp {
    VM* vm = nullptr;
    Value list;
    Value needle;
    size_t index = 0;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(needle);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step suspend(const Value& receiver, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step resume(Value input) {
        const auto& vec = static_cast<ObjList*>(list.asObj())->vec;
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            if (vm->evaluateTruthiness(input)) return done(Value(true));
            ++index;
        }
        for (; index < vec.size(); ++index) {
            const Value& e = vec[index];
            if (needle.isString() && e.isString()) {
                if (needle.asString() == e.asString()) return done(Value(true));
                continue;
            }
            if (needle.isInstance() || e.isInstance()) {
                ObjClosure* method = nullptr;
                ObjClass* owner = nullptr;
                Value receiver;
                Value other;
                if (needle.isInstance()) {
                    auto found = vm->findDunder(needle, "__eq__");
                    method = found.first;
                    owner = found.second;
                    receiver = needle;
                    other = e;
                }
                if (!method && e.isInstance()) {
                    auto found = vm->findDunder(e, "__eq__");
                    method = found.first;
                    owner = found.second;
                    receiver = e;
                    other = needle;
                }
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(receiver, "__eq__", other);
                    }
                    // 边界：原生 dunder 由扩展实现，返回值按标量真值处理；语言无法定义原生
                    // dunder，因此这里不会同步执行脚本 __bool__。
                    if (vm->evaluateTruthiness(vm->callDunder(receiver, method, owner, {other}))) return done(Value(true));
                    continue;
                }
            }
            if (Value::equals(needle, e)) return done(Value(true));
        }
        return done(Value(false));
    }
};

std::shared_ptr<Continuation> VM::makeListContainsOperation(const Value& list, const Value& needle) {
    if (!list.isObjType(ObjType::LIST)) return nullptr;
    const auto& vec = static_cast<ObjList*>(list.asObj())->vec;
    bool needed = needle.isInstance();
    if (!needed) {
        for (auto& e : vec) {
            if (e.isInstance()) { needed = true; break; }
        }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ListContainsOp>();
    call->vm = this;
    call->list = list;
    call->needle = needle;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}
struct VM::ListScanOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 has / 1 indexOf / 2 count / 3 remove
    Value list;
    Value needle;
    size_t index = 0;
    int count = 0;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(needle);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step suspend(const Value& receiver, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step matched() {
        if (kind == 0) return done(Value(true));
        if (kind == 1) return done(Value::fromInt32(static_cast<int32_t>(index)));
        if (kind == 2) { ++count; ++index; return Step{}; }
        auto* l = static_cast<ObjList*>(list.asObj());
        l->vec.erase(l->vec.begin() + static_cast<std::ptrdiff_t>(index));
        return done(list);
    }

    Step resume(Value input) {
        auto* l = static_cast<ObjList*>(list.asObj());
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            if (vm->evaluateTruthiness(input)) {
                if (kind == 2) { ++count; ++index; }
                else return matched();
            } else {
                ++index;
            }
        }
        for (; index < l->vec.size(); ++index) {
            const Value& e = l->vec[index];
            bool eq = false;
            if (needle.isString() && e.isString()) {
                eq = needle.asString() == e.asString();
            } else if (needle.isInstance() || e.isInstance()) {
                ObjClosure* method = nullptr;
                ObjClass* owner = nullptr;
                Value receiver;
                Value other;
                if (needle.isInstance()) {
                    auto found = vm->findDunder(needle, "__eq__");
                    method = found.first; owner = found.second; receiver = needle; other = e;
                }
                if (!method && e.isInstance()) {
                    auto found = vm->findDunder(e, "__eq__");
                    method = found.first; owner = found.second; receiver = e; other = needle;
                }
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(receiver, "__eq__", other);
                    }
                    eq = vm->evaluateTruthiness(vm->callDunder(receiver, method, owner, {other}));
                } else {
                    eq = Value::equals(needle, e);
                }
            } else {
                eq = Value::equals(needle, e);
            }
            if (eq) {
                if (kind == 2) { ++count; continue; }
                return matched();
            }
        }
        if (kind == 0) return done(Value(false));
        if (kind == 1) return done(Value::fromInt32(-1));
        if (kind == 2) return done(Value::fromInt32(count));
        JC2_THROW(RuntimeError, "remove() value not found.");
    }
};

std::shared_ptr<Continuation> VM::makeListScanOperation(int kind, const Value& list, const Value& needle) {
    if (!list.isObjType(ObjType::LIST)) return nullptr;
    const auto& vec = static_cast<ObjList*>(list.asObj())->vec;
    bool needed = needle.isInstance();
    if (!needed) {
        for (auto& e : vec) {
            if (e.isInstance()) { needed = true; break; }
        }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ListScanOp>();
    call->vm = this;
    call->kind = kind;
    call->list = list;
    call->needle = needle;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerListScanOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        if (args.empty()) return std::shared_ptr<Continuation>();
        return makeListScanOperation(kind, self, args[0]);
    };
}
struct VM::SetAlgebraOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 union / 1 intersection / 2 difference / 3 symdiff / 4 subset / 5 superset / 6 disjoint
    Value a;
    Value b;
    Value result;
    std::vector<Value> keys;
    std::vector<Value> others;
    size_t index = 0;
    bool insertPhase = false;
    std::shared_ptr<KeyLookup> lookup;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(a);
        heap.markValue(b);
        heap.markValue(result);
        for (auto& v : keys) heap.markValue(v);
        for (auto& v : others) heap.markValue(v);
        if (lookup) lookup->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step startInsert() {
        lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Set, result, keys[index],
                                             Value::none(), LookupMode::Insert, false);
        return lookup->resume(Value::none());
    }

    Step resume(Value input) {
        for (;;) {
            if (lookup) {
                Step s = lookup->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                bool hit = s.value.isBool() ? s.value.asBool() : false;
                lookup.reset();
                input = Value::none();
                if (!insertPhase) {
                    bool keep = false;
                    if (kind == 0) keep = true;
                    else if (kind == 1) keep = hit;
                    else if (kind == 2) keep = !hit;
                    else if (kind == 3) keep = !hit;
                    else if (kind == 4) { if (!hit) return done(Value(false)); }
                    else if (kind == 5) { if (!hit) return done(Value(false)); }
                    else if (kind == 6) { if (hit) return done(Value(false)); }
                    if (kind >= 4) { ++index; continue; }
                    if (keep) {
                        insertPhase = true;
                        Step ins = startInsert();
                        if (ins.kind != StepKind::Done) return ins;
                        lookup.reset();
                    }
                    ++index;
                    insertPhase = false;
                    continue;
                }
                ++index;
                insertPhase = false;
                continue;
            }
            if (index >= keys.size()) {
                if (kind >= 4) return done(Value(true));
                return done(result);
            }
            if (others.empty()) {
                insertPhase = true;
                Step ins = startInsert();
                if (ins.kind != StepKind::Done) return ins;
                lookup.reset();
                ++index;
                insertPhase = false;
                continue;
            }
            lookup = std::make_shared<KeyLookup>(vm, LookupContainer::Set, others[index], keys[index],
                                                 Value::none(), LookupMode::Has, false);
            Step s = lookup->resume(Value::none());
            if (s.kind != StepKind::Done) return s;
            lookup.reset();
            bool hit = s.value.isBool() ? s.value.asBool() : false;
            bool keep = (kind == 1) ? hit : !hit;
            if (kind >= 4) {
                if ((kind == 4 || kind == 5) && !hit) return done(Value(false));
                if (kind == 6 && hit) return done(Value(false));
                ++index;
                continue;
            }
            if (keep) {
                insertPhase = true;
                Step ins = startInsert();
                if (ins.kind != StepKind::Done) return ins;
                lookup.reset();
            }
            ++index;
            insertPhase = false;
        }
    }
};

std::shared_ptr<Continuation> VM::makeSetAlgebraOperation(int kind, const Value& a, const Value& b) {
    if (!a.isObjType(ObjType::SET) || !b.isObjType(ObjType::SET)) return nullptr;
    auto call = std::make_shared<SetAlgebraOp>();
    call->vm = this;
    call->kind = kind;
    call->a = a;
    call->b = b;
    auto collect = [](ObjSet* s, std::vector<Value>& out) {
        for (size_t i = 0; i < s->storageSize(); ++i) {
            if (!s->isAlive(i)) continue;
            out.push_back(s->keyAt(i));
        }
    };
    auto* sa = static_cast<ObjSet*>(a.asObj());
    auto* sb = static_cast<ObjSet*>(b.asObj());
    bool needed = false;
    for (size_t i = 0; i < sa->storageSize() && !needed; ++i) {
        if (sa->isAlive(i) && sa->keyAt(i).isInstance()) needed = true;
    }
    for (size_t i = 0; i < sb->storageSize() && !needed; ++i) {
        if (sb->isAlive(i) && sb->keyAt(i).isInstance()) needed = true;
    }
    if (!needed) return nullptr;
    auto* result = GcHeap::get().allocate<ObjSet>();
    call->result = Value(result);
    if (kind == 0) {
        collect(sa, call->keys);
        collect(sb, call->keys);
    } else if (kind == 3) {
        collect(sa, call->keys);
        collect(sb, call->keys);
        for (size_t i = 0; i < call->keys.size(); ++i) {
            call->others.push_back(i < static_cast<size_t>(sa->liveSize()) ? b : a);
        }
    } else if (kind == 4) {
        collect(sa, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(b); }
    } else if (kind == 5) {
        collect(sb, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(a); }
    } else if (kind == 6) {
        collect(sa, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(b); }
    } else {
        collect(sa, call->keys);
        for (auto& k : call->keys) { (void)k; call->others.push_back(b); }
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerSetAlgebraOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        if (args.empty()) return std::shared_ptr<Continuation>();
        return makeSetAlgebraOperation(kind, self, args[0]);
    };
}
struct VM::CompareOp {
    VM* vm = nullptr;
    Value a;
    Value b;
    int phase = 0;
    bool awaiting = false;
    bool hasLt = false;
    bool lessAB = false;
    bool lessBA = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(a);
        heap.markValue(b);
    }

    Step done(int sign) {
        Step s;
        s.kind = StepKind::Done;
        s.value = Value(sign);
        return s;
    }
    Step suspend(const Value& recv, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = recv;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step resume(Value input) {
        for (;;) {
            if (awaiting) {
                awaiting = false;
                if ((phase == 3 || phase == 4) && input.isInstance()) {
                    auto f = vm->findDunder(input, "__bool__");
                    if (f.first && f.first->isBytecode()) {
                        Step s;
                        s.kind = StepKind::Suspend;
                        s.receiver = input;
                        s.method = "__bool__";
                        awaiting = true;
                        return s;
                    }
                }
                if (phase == 0) return done(VM::compareResultSign(input, "__cmp__"));
                if (phase == 1) return done(VM::compareResultSign(input, "__rcmp__"));
                if (phase == 2) return done(-VM::compareResultSign(input, "__cmp__"));
                if (phase == 3) { lessAB = vm->evaluateTruthiness(input); hasLt = true; phase = 4; continue; }
                if (phase == 4) { lessBA = vm->evaluateTruthiness(input); hasLt = true; phase = 5; continue; }
            }
            if (phase == 0) {
                if (a.isInstance()) {
                    auto f = vm->findDunder(a, "__cmp__");
                    if (f.first) { awaiting = true; return suspend(a, "__cmp__", b); }
                }
                phase = 1;
            } else if (phase == 1) {
                if (b.isInstance()) {
                    auto f = vm->findDunder(b, "__rcmp__");
                    if (f.first) { awaiting = true; return suspend(b, "__rcmp__", a); }
                }
                phase = 2;
            } else if (phase == 2) {
                if (b.isInstance()) {
                    auto f = vm->findDunder(b, "__cmp__");
                    if (f.first) { awaiting = true; return suspend(b, "__cmp__", a); }
                }
                phase = 3;
            } else if (phase == 3) {
                if (a.isInstance()) {
                    auto f = vm->findDunder(a, "__lt__");
                    if (f.first) { hasLt = true; awaiting = true; return suspend(a, "__lt__", b); }
                }
                phase = 4;
            } else if (phase == 4) {
                if (b.isInstance()) {
                    auto f = vm->findDunder(b, "__lt__");
                    if (f.first) { hasLt = true; awaiting = true; return suspend(b, "__lt__", a); }
                }
                phase = 5;
            } else {
                if (hasLt) {
                    if (lessAB) return done(-1);
                    if (lessBA) return done(1);
                    if (Value::equals(a, b)) return done(0);
                    JC2_THROW(TypeError, "Values are not totally ordered with __lt__/__eq__: " + a.typeName() + " and " + b.typeName() + ".");
                }
                return done(vm->compareValues(a, b));
            }
        }
    }
};

struct VM::OrderOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 sort / 1 min / 2 max
    Value list;
    std::vector<Value> items;
    std::vector<Value> sorted;
    size_t i = 0;
    size_t j = 0;
    Value best;
    std::shared_ptr<CompareOp> cmp;
    Value cmpValue;
    bool awaitingCmp = false;
    bool sourceIsString = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(best);
        for (auto& v : items) heap.markValue(v);
        for (auto& v : sorted) heap.markValue(v);
        heap.markValue(cmpValue);
        if (cmp) cmp->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step runCompare(Value lhs, Value rhs) {
        cmp = std::make_shared<CompareOp>();
        cmp->vm = vm;
        cmp->a = std::move(lhs);
        cmp->b = std::move(rhs);
        return cmp->resume(Value::none());
    }

    void handleSign(int sign) {
        if (kind == 1 || kind == 2) {
            if ((kind == 2 && sign > 0) || (kind == 1 && sign < 0)) best = items[i];
            ++i;
            return;
        }
        if (sign <= 0) {
            sorted.insert(sorted.begin() + static_cast<std::ptrdiff_t>(j), items[i]);
            ++i;
            j = sorted.size();
        } else {
            --j;
        }
    }

    Step resume(Value input) {
        for (;;) {
            if (awaitingCmp) {
                awaitingCmp = false;
                int sign = vm->compareResultSign(input, "sort() comparator");
                handleSign(sign);
                input = Value::none();
                continue;
            }
            if (cmp) {
                Step s = cmp->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                int sign = s.value.asInt32();
                cmp.reset();
                input = Value::none();
                handleSign(sign);
                continue;
            }
            if (kind == 1 || kind == 2) {
                if (i >= items.size()) return done(best);
                Step s = runCompare(items[i], best);
                if (s.kind != StepKind::Done) return s;
                handleSign(s.value.asInt32());
                cmp.reset();
                continue;
            }
            if (i >= items.size()) {
                if (kind == 3 && sourceIsString) {
                    std::string out;
                    for (auto& v : sorted) out += v.asString();
                    return done(Value(out));
                }
                if (kind == 3) {
                    auto* out = GcHeap::get().allocate<ObjList>();
                    GcObjGuard guard(out);
                    out->vec = sorted;
                    return done(Value(out));
                }
                static_cast<ObjList*>(list.asObj())->vec = sorted;
                return done(list);
            }
            if (j == 0) {
                sorted.insert(sorted.begin(), items[i]);
                ++i;
                j = sorted.size();
                continue;
            }
            if (cmpValue.isFunctionClosure() && cmpValue.asFunction()->isBytecode()) {
                Step s;
                s.kind = StepKind::Suspend;
                s.callee = cmpValue.asFunction();
                s.args = {sorted[j - 1], items[i]};
                awaitingCmp = true;
                return s;
            }
            Step s = runCompare(sorted[j - 1], items[i]);
            if (s.kind != StepKind::Done) return s;
            handleSign(s.value.asInt32());
            cmp.reset();
        }
    }
};

std::shared_ptr<Continuation> VM::makeOrderOperation(int kind, const Value& self, const std::vector<Value>& args) {
    if (kind == 0 && !self.isObjType(ObjType::LIST)) return nullptr;
    if ((kind == 1 || kind == 2) && !self.isObjType(ObjType::LIST) && !self.isObjType(ObjType::SET)) return nullptr;
    if (kind == 3 && !self.isObjType(ObjType::LIST) && !self.isString()
        && !self.isObjType(ObjType::REAL_MATRIX) && !self.isObjType(ObjType::COMPLEX_MATRIX)) {
        return nullptr;
    }
    auto call = std::make_shared<OrderOp>();
    call->vm = this;
    call->kind = kind;
    call->list = self;
    if (!args.empty() && args[0].isFunctionClosure() && args[0].asFunction()->isBytecode()) {
        call->cmpValue = args[0];
    }
    if (self.isObjType(ObjType::LIST)) {
        call->items = static_cast<ObjList*>(self.asObj())->vec;
    } else if (self.isString()) {
        auto* objStr = self.asObjString();
        call->sourceIsString = true;
        if (objStr->isAscii) {
            for (char ch : objStr->str) call->items.push_back(Value(std::string(1, ch)));
        } else {
            for (size_t ci = 0; ci < objStr->charLength; ++ci) {
                call->items.push_back(Value(utf8::substring(objStr->str, ci, 1, false)));
            }
        }
    } else if (self.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
        for (int r = 0; r < m.getRows(); ++r)
            for (int c = 0; c < m.getCols(); ++c) call->items.push_back(Value(m(r, c)));
    } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
        for (int r = 0; r < m.getRows(); ++r)
            for (int c = 0; c < m.getCols(); ++c) call->items.push_back(Value(m(r, c)));
    } else {
        auto* s = static_cast<ObjSet*>(self.asObj());
        for (size_t idx = 0; idx < s->storageSize(); ++idx) {
            if (s->isAlive(idx)) call->items.push_back(s->keyAt(idx));
        }
    }
    bool needed = !call->cmpValue.isNone();
    for (auto& v : call->items) {
        if (v.isInstance()) { needed = true; break; }
    }
    if (!needed || call->items.empty()) return nullptr;
    if (kind == 0 || kind == 3) {
        call->sorted.push_back(call->items[0]);
        call->i = 1;
        call->j = call->sorted.size();
    } else {
        call->best = call->items[0];
        call->i = 1;
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerOrderOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        (void)args;
        return makeOrderOperation(kind, self, args);
    };
}
struct VM::CallbackOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 map / 1 filter / 2 any / 3 all / 4 countIf / 5 reduce
    Value list;
    std::vector<Value> items;
    ObjClosure* fn = nullptr;
    size_t index = 0;
    std::vector<Value> out;
    int count = 0;
    Value acc;
    bool haveAcc = false;
    bool dictMode = false;
    Value dictResult;
    std::shared_ptr<KeyLookup> insertLookup;
    bool awaitingCall = false;
    bool awaitingTruth = false;
    bool groupInsert = false;
    bool stringMode = false;
    bool setMode = false;
    Value setContainer;
    std::shared_ptr<Continuation> setInner;
    int matrixKind = 0;
    int matrixRows = 1;
    int matrixCols = 1;
    Value groupKey;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        heap.markValue(acc);
        heap.markValue(groupKey);
        heap.markValue(dictResult);
        heap.markValue(setContainer);
        for (auto& v : items) heap.markValue(v);
        for (auto& v : out) heap.markValue(v);
        if (insertLookup) insertLookup->mark();
        if (setInner && setInner->mark) setInner->mark();
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step finishList() {
        auto* l = GcHeap::get().allocate<ObjList>();
        GcObjGuard guard(l);
        l->vec = out;
        return done(Value(l));
    }

    Step finishSet() {
        auto* s = GcHeap::get().allocate<ObjSet>();
        GcObjGuard guard(s);
        setContainer = Value(s);
        setInner = vm->makeContainerInsertOperation(true, setContainer, out, {});
        if (!setInner) {
            for (auto& v : out) s->add(v);
            return done(setContainer);
        }
        Step st = setInner->resume(Value::none());
        if (st.kind != StepKind::Done) return st;
        setInner.reset();
        return done(setContainer);
    }

    Value listValue() {
        auto* l = GcHeap::get().allocate<ObjList>();
        l->vec = out;
        return Value(l);
    }

    bool pairOf(const Value& v, Value& k, Value& val) {
        if (!v.isObjType(ObjType::LIST)) return false;
        auto* l = static_cast<ObjList*>(v.asObj());
        if (l->vec.size() != 2) return false;
        k = l->vec[0];
        val = l->vec[1];
        return true;
    }

    void startInsert(const Value& k, const Value& val) {
        insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, k, val,
                                                  LookupMode::Insert, false);
    }

    int applyTruth(bool truth, Value& resultValue) {
        if (kind == 1) {
            if (truth) {
                if (dictMode) {
                    Value k, val;
                    if (!pairOf(items[index], k, val)) JC2_THROW(TypeError, "filter() item is not a pair.");
                    startInsert(k, val);
                    return 2;
                }
                out.push_back(items[index]);
            }
        } else if (kind == 2) {
            if (truth) { resultValue = Value(true); return 1; }
        } else if (kind == 3) {
            if (!truth) { resultValue = Value(false); return 1; }
        } else if (kind == 4) {
            if (truth) ++count;
        }
        ++index;
        return 0;
    }

    Step resume(Value input) {
        for (;;) {
            if (setInner) {
                Step s = setInner->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                setInner.reset();
                return done(setContainer);
            }
            if (insertLookup) {
                Step s = insertLookup->resume(std::move(input));
                if (s.kind != StepKind::Done) return s;
                Value got = std::move(s.value);
                bool wasInsert = groupInsert;
                insertLookup.reset();
                if (kind == 8 && !wasInsert) {
                    if (got.isUninit()) {
                        auto* groupList = GcHeap::get().allocate<ObjList>();
                        groupList->vec.push_back(items[index]);
                        groupInsert = true;
                        insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, groupKey,
                                                                   Value(groupList), LookupMode::Insert, false);
                        Step is = insertLookup->resume(Value::none());
                        if (is.kind != StepKind::Done) return is;
                        insertLookup.reset();
                        groupInsert = false;
                    } else {
                        static_cast<ObjList*>(got.asObj())->vec.push_back(items[index]);
                    }
                    ++index;
                    input = Value::none();
                    continue;
                }
                groupInsert = false;
                ++index;
                input = Value::none();
                continue;
            }
            if (awaitingTruth) {
                awaitingTruth = false;
                if (input.isInstance()) {
                    auto f = vm->findDunder(input, "__bool__");
                    if (f.first && f.first->isBytecode()) {
                        Step s;
                        s.kind = StepKind::Suspend;
                        s.receiver = input;
                        s.method = "__bool__";
                        awaitingTruth = true;
                        return s;
                    }
                }
                Value r;
                int c = applyTruth(vm->evaluateTruthiness(input), r);
                if (c == 1) return done(r);
                if (c == 2) {
                    Step s = insertLookup->resume(Value::none());
                    if (s.kind != StepKind::Done) return s;
                    insertLookup.reset();
                    ++index;
                }
                continue;
            }
            if (awaitingCall) {
                awaitingCall = false;
                if (kind == 8) {
                    groupKey = input;
                    insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, groupKey,
                                                               Value::none(), LookupMode::Get, true);
                    Step gs = insertLookup->resume(Value::none());
                    if (gs.kind != StepKind::Done) return gs;
                    Value got = std::move(gs.value);
                    insertLookup.reset();
                    if (got.isUninit()) {
                        auto* groupList = GcHeap::get().allocate<ObjList>();
                        groupList->vec.push_back(items[index]);
                        groupInsert = true;
                        insertLookup = std::make_shared<KeyLookup>(vm, LookupContainer::Dict, dictResult, groupKey,
                                                                   Value(groupList), LookupMode::Insert, false);
                        Step is = insertLookup->resume(Value::none());
                        if (is.kind != StepKind::Done) return is;
                        insertLookup.reset();
                        groupInsert = false;
                    } else {
                        static_cast<ObjList*>(got.asObj())->vec.push_back(items[index]);
                    }
                    ++index;
                    continue;
                }
                if (kind == 6 || kind == 7) {
                    Value k, v;
                    if (!pairOf(items[index], k, v)) JC2_THROW(TypeError, "dict key/value callback item is not a pair.");
                    Value nk = (kind == 6) ? k : input;
                    Value nv = (kind == 6) ? input : v;
                    startInsert(nk, nv);
                    Step s = insertLookup->resume(Value::none());
                    if (s.kind != StepKind::Done) return s;
                    insertLookup.reset();
                    ++index;
                    continue;
                }
                if (kind == 0) {
                    if (dictMode) {
                        Value k, val;
                        if (!pairOf(input, k, val)) JC2_THROW(TypeError, "map() callback must return a @[key, value] pair.");
                        startInsert(k, val);
                        Step s = insertLookup->resume(Value::none());
                        if (s.kind != StepKind::Done) return s;
                        insertLookup.reset();
                        ++index;
                        continue;
                    }
                    out.push_back(input);
                    ++index;
                    continue;
                }
                if (kind == 5) {
                    acc = input;
                    ++index;
                    continue;
                }
                bool truth = input.truthy();
                if (input.isInstance()) {
                    auto f = vm->findDunder(input, "__bool__");
                    if (f.first) {
                        if (f.first->isBytecode()) {
                            Step s;
                            s.kind = StepKind::Suspend;
                            s.receiver = input;
                            s.method = "__bool__";
                            awaitingTruth = true;
                            return s;
                        }
                        truth = vm->evaluateTruthiness(input);
                    }
                }
                Value r;
                int c = applyTruth(truth, r);
                if (c == 1) return done(r);
                if (c == 2) {
                    Step s = insertLookup->resume(Value::none());
                    if (s.kind != StepKind::Done) return s;
                    insertLookup.reset();
                    ++index;
                }
                continue;
            }
            if (index >= items.size()) {
                if (kind == 8) return done(dictResult);
                if (kind == 0 && matrixKind != 0) {
                    std::vector<double> rd;
                    std::vector<Complex> rc;
                    bool hasComp = false;
                    for (auto& v : out) {
                        if (!hasComp && v.isComplex()) {
                            hasComp = true;
                            for (double d : rd) rc.push_back(Complex(d));
                            rc.push_back(v.asComplex());
                            continue;
                        }
                        if (hasComp) {
                            try { rc.push_back(v.asComplex()); }
                            catch (...) { return done(listValue()); }
                        } else {
                            try { rd.push_back(v.asFloat()); }
                            catch (...) {
                                try {
                                    Complex c = v.asComplex();
                                    hasComp = true;
                                    for (double d : rd) rc.push_back(Complex(d));
                                    rc.push_back(c);
                                } catch (...) { return done(listValue()); }
                            }
                        }
                    }
                    if (hasComp) return done(Value(ComplexMatrix(matrixRows, matrixCols, rc)));
                    return done(Value(RealMatrix(matrixRows, matrixCols, rd)));
                }
                if (kind == 1 && matrixKind == 1) {
                    std::vector<double> kept;
                    for (auto& v : out) kept.push_back(v.asFloat());
                    int n = static_cast<int>(kept.size());
                    if (n == 0) return done(Value(RealMatrix(1, 0)));
                    return done(Value(RealMatrix(1, n, kept)));
                }
                if (kind == 1 && matrixKind == 2) {
                    std::vector<Complex> kept;
                    for (auto& v : out) kept.push_back(v.asComplex());
                    int n = static_cast<int>(kept.size());
                    if (n == 0) return done(Value(ComplexMatrix(1, 0)));
                    return done(Value(ComplexMatrix(1, n, kept)));
                }
                if (kind == 1 && stringMode) {
                    std::string kept;
                    for (auto& v : out) kept += v.asString();
                    return done(Value(kept));
                }
                if (setMode) return finishSet();
                if (kind == 0 || kind == 1 || kind == 6 || kind == 7) return dictMode ? done(dictResult) : finishList();
                if (kind == 2) return done(Value(false));
                if (kind == 3) return done(Value(true));
                if (kind == 5) {
                    if (!haveAcc) JC2_THROW(RuntimeError, "reduce() on empty.");
                    return done(acc);
                }
                return done(Value::fromInt32(count));
            }
            if (kind == 5 && !haveAcc) {
                acc = items[index];
                haveAcc = true;
                ++index;
                continue;
            }
            Step s;
            s.kind = StepKind::Suspend;
            s.callee = fn;
            if (kind == 6 || kind == 7) {
                Value k, v;
                if (!pairOf(items[index], k, v)) JC2_THROW(TypeError, "dict key/value callback item is not a pair.");
                s.args = {kind == 6 ? v : k};
            } else {
                s.args = (kind == 5) ? std::vector<Value>{acc, items[index]} : std::vector<Value>{items[index]};
            }
            awaitingCall = true;
            return s;
        }
    }
};


std::shared_ptr<Continuation> VM::makeCallbackOperation(int kind, const Value& self, const std::vector<Value>& args) {
    if (args.empty() || !args[0].isFunctionClosure()) return nullptr;
    auto fn = args[0].asFunction();
    if (!fn->isBytecode()) return nullptr;
    auto call = std::make_shared<CallbackOp>();
    call->vm = this;
    call->kind = kind;
    call->list = self;
    call->fn = fn;
    if (self.isObjType(ObjType::SET) && (kind == 0 || kind == 1)) call->setMode = true;
    if (kind == 8) {
        call->dictResult = Value(GcHeap::get().allocate<ObjDict>());
    }
    if (kind == 5 && args.size() > 1 && !args[1].isUninit() && !args[1].isNone()) {
        call->acc = args[1];
        call->haveAcc = true;
    }
    if (self.isObjType(ObjType::LIST)) {
        call->items = static_cast<ObjList*>(self.asObj())->vec;
    } else if (self.isObjType(ObjType::SET)) {
        auto* s = static_cast<ObjSet*>(self.asObj());
        for (size_t idx = 0; idx < s->storageSize(); ++idx) {
            if (s->isAlive(idx)) call->items.push_back(s->keyAt(idx));
        }
    } else if (self.isObjType(ObjType::DICT)) {
        auto* d = static_cast<ObjDict*>(self.asObj());
        call->dictMode = true;
        call->dictResult = Value(GcHeap::get().allocate<ObjDict>());
        for (size_t idx = 0; idx < d->storageSize(); ++idx) {
            if (!d->isAlive(idx)) continue;
            auto* pair = GcHeap::get().allocate<ObjList>();
            pair->vec.push_back(d->keyAt(idx));
            pair->vec.push_back(d->values[idx]);
            pair->is_frozen = true;
            call->items.push_back(Value(pair));
        }
    } else if (self.isString()) {
        auto* objStr = self.asObjString();
        if (objStr->isAscii) {
            for (char ch : objStr->str) call->items.push_back(Value(std::string(1, ch)));
        } else {
            for (size_t ci = 0; ci < objStr->charLength; ++ci) {
                call->items.push_back(Value(utf8::substring(objStr->str, ci, 1, false)));
            }
        }
        call->stringMode = (kind == 1);
    } else if (self.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(self.asObj())->mat;
        call->matrixKind = 1;
        call->matrixRows = m.getRows();
        call->matrixCols = m.getCols();
        for (double d : m.rawData()) {
            call->items.push_back(Value(d));
        }
    } else if (self.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(self.asObj())->mat;
        call->matrixKind = 2;
        call->matrixRows = m.getRows();
        call->matrixCols = m.getCols();
        for (const auto& c : m.rawData()) {
            call->items.push_back(Value(c));
        }
    } else {
        return nullptr;
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerCallbackOperation(ObjClosure* closure, int kind) {
    nativeOperationFactories[closure] = [this, kind](const Value& self, const std::vector<Value>& args) {
        return makeCallbackOperation(kind, self, args);
    };
}
struct VM::JoinOp {
    VM* vm = nullptr;
    Value self;
    std::string delim;
    std::vector<Value> items;
    std::string out;
    size_t index = 0;
    bool awaiting = false;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(self);
        for (auto& v : items) heap.markValue(v);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step resume(Value input) {
        for (;;) {
            if (awaiting) {
                awaiting = false;
                if (input.isString()) out += input.asString();
                else out += input.toString();
                ++index;
                continue;
            }
            if (index >= items.size()) return done(Value(out));
            if (index > 0) out += delim;
            const Value& e = items[index];
            if (e.isInstance()) {
                auto f = vm->findDunder(e, "__str__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = e;
                    s.method = "__str__";
                    awaiting = true;
                    return s;
                }
                auto r = vm->findDunder(e, "__repr__");
                if (r.first && r.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = e;
                    s.method = "__repr__";
                    awaiting = true;
                    return s;
                }
            }
            if (e.isString()) out += e.asString();
            else out += e.toString();
            ++index;
        }
    }
};

std::shared_ptr<Continuation> VM::makeJoinOperation(const Value& self, const std::vector<Value>& args) {
    if (args.empty() || !args[0].isString()) return nullptr;
    std::vector<Value> items;
    if (self.isObjType(ObjType::LIST)) {
        items = static_cast<ObjList*>(self.asObj())->vec;
    } else if (self.isObjType(ObjType::SET)) {
        auto* s = static_cast<ObjSet*>(self.asObj());
        for (size_t idx = 0; idx < s->storageSize(); ++idx) {
            if (s->isAlive(idx)) items.push_back(s->keyAt(idx));
        }
    } else {
        return nullptr;
    }
    bool needed = false;
    for (auto& e : items) {
        if (!e.isInstance()) continue;
        auto f = findDunder(e, "__str__");
        if (f.first && f.first->isBytecode()) { needed = true; break; }
        auto r = findDunder(e, "__repr__");
        if (r.first && r.first->isBytecode()) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<JoinOp>();
    call->vm = this;
    call->self = self;
    call->delim = args[0].asString();
    call->items = std::move(items);
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerJoinOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) {
        return makeJoinOperation(self, args);
    };
}
struct VM::TruthinessOp {
    VM* vm = nullptr;
    int kind = 0;   // 0 not / 1 and / 2 or / 3 assert
    std::vector<Value> values;
    size_t index = 0;
    bool awaiting = false;
    std::string failMessage;

    void mark() {
        GcHeap& heap = GcHeap::get();
        for (auto& v : values) heap.markValue(v);
    }

    Step done(bool b) {
        Step s;
        s.kind = StepKind::Done;
        s.value = Value(b);
        return s;
    }

    Step next() {
        if (index >= values.size()) return done(kind == 1);
        const Value& v = values[index];
        if (v.isInstance()) {
            auto f = vm->findDunder(v, "__bool__");
            if (f.first) {
                if (f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = v;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
                return apply(vm->evaluateTruthiness(v));
            }
        }
        return apply(v.truthy());
    }

    Step apply(bool truth) {
        if (kind == 3) {
            if (!truth) JC2_THROW(RuntimeError, failMessage);
            return done(true);
        }
        if (kind == 0) return done(!truth);
        if (kind == 1) {
            if (!truth) return done(false);
            ++index;
            if (index >= values.size()) return done(true);
            return next();
        }
        if (truth) return done(true);
        ++index;
        if (index >= values.size()) return done(false);
        return next();
    }

    Step resume(Value input) {
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            return apply(vm->evaluateTruthiness(input));
        }
        return next();
    }
};

std::shared_ptr<Continuation> VM::makeTruthinessOperation(int kind, const std::vector<Value>& args) {
    bool needed = false;
    for (auto& v : args) {
        if (!v.isInstance()) continue;
        auto f = findDunder(v, "__bool__");
        if (f.first) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<TruthinessOp>();
    call->vm = this;
    call->kind = kind;
    if (kind == 3) {
        call->failMessage = "Assertion Failed";
        if (args.size() > 1) {
            if (args[1].isString()) call->failMessage += ": " + args[1].asString();
            else call->failMessage += ": " + args[1].toString();
        }
        call->values = {args[0]};
    } else {
        call->values = args;
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}
struct VM::ListUniqueOp {
    VM* vm = nullptr;
    Value list;
    size_t i = 0;
    size_t j = 0;
    bool awaiting = false;
    std::vector<Value> kept;

    void mark() {
        GcHeap& heap = GcHeap::get();
        heap.markValue(list);
        for (auto& v : kept) heap.markValue(v);
    }

    Step done(Value v) {
        Step s;
        s.kind = StepKind::Done;
        s.value = std::move(v);
        return s;
    }

    Step suspend(const Value& receiver, const char* method, const Value& other) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = {other};
        return s;
    }

    Step resume(Value input) {
        auto* l = static_cast<ObjList*>(list.asObj());
        if (awaiting) {
            awaiting = false;
            if (input.isInstance()) {
                auto f = vm->findDunder(input, "__bool__");
                if (f.first && f.first->isBytecode()) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = input;
                    s.method = "__bool__";
                    awaiting = true;
                    return s;
                }
            }
            if (vm->evaluateTruthiness(input)) { ++i; j = 0; }
            else { ++j; }
        }
        for (;;) {
            if (i >= l->vec.size()) {
                auto* out = GcHeap::get().allocate<ObjList>();
                GcObjGuard guard(out);
                out->vec = kept;
                return done(Value(out));
            }
            if (j >= kept.size()) {
                kept.push_back(l->vec[i]);
                ++i;
                j = 0;
                continue;
            }
            const Value& a = l->vec[i];
            const Value& b = kept[j];
            bool eq = false;
            if (a.isString() && b.isString()) {
                eq = a.asString() == b.asString();
            } else if (a.isInstance() || b.isInstance()) {
                ObjClosure* method = nullptr;
                ObjClass* owner = nullptr;
                Value receiver;
                Value other;
                if (a.isInstance()) {
                    auto found = vm->findDunder(a, "__eq__");
                    method = found.first; owner = found.second; receiver = a; other = b;
                }
                if (!method && b.isInstance()) {
                    auto found = vm->findDunder(b, "__eq__");
                    method = found.first; owner = found.second; receiver = b; other = a;
                }
                if (method) {
                    if (method->isBytecode()) {
                        awaiting = true;
                        return suspend(receiver, "__eq__", other);
                    }
                    eq = vm->evaluateTruthiness(vm->callDunder(receiver, method, owner, {other}));
                } else {
                    eq = Value::equals(a, b);
                }
            } else {
                eq = Value::equals(a, b);
            }
            if (eq) { ++i; j = 0; }
            else { ++j; }
        }
    }
};

std::shared_ptr<Continuation> VM::makeListUniqueOperation(const Value& list) {
    if (!list.isObjType(ObjType::LIST)) return nullptr;
    bool needed = false;
    for (auto& v : static_cast<ObjList*>(list.asObj())->vec) {
        if (v.isInstance()) { needed = true; break; }
    }
    if (!needed) return nullptr;
    auto call = std::make_shared<ListUniqueOp>();
    call->vm = this;
    call->list = list;
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value in) { return call->resume(std::move(in)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

void VM::registerListUniqueOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) {
        (void)args;
        return makeListUniqueOperation(self);
    };
}



void VM::registerLenMethodOperation(ObjClosure* closure) {
    nativeOperationFactories[closure] = [this](const Value& self, const std::vector<Value>& args) -> std::shared_ptr<Continuation> {
        if (!args.empty()) return nullptr;
        return makeProtocolOperation(ProtocolKind::Len, {self}, " ", "\n");
    };
}


bool VM::scheduleProtocolDunder(const Value& self, ObjClosure* method, ObjClass* owner,
                                std::vector<Value> args, int dst,
                                ProtocolContinuation continuation, int& outDepth,
                                int resumeIp, int resumeRegister, int sign, int retryKwArgc,
                                ObjSpread* spread, int compareOp) {
    if (!method || !method->isBytecode()) return false;
    Invocation invocation;
    invocation.fnIdx = method->compiledFnIndex;
    invocation.closure = method;
    invocation.self = self;
    invocation.ownerClass = Value(owner);
    invocation.args = std::move(args);
    invocation.sink = ReturnSink{ReturnSink::Kind::Register, dst};
    invocation.continuation = continuation;
    invocation.continuationResumeIp = resumeIp;
    invocation.continuationResumeRegister = resumeRegister;
    invocation.continuationSign = sign;
    invocation.continuationKwArgc = retryKwArgc;
    invocation.continuationOwner = owner;
    invocation.continuationSpread = spread;
    invocation.continuationCompareOp = compareOp;
    outDepth = pushInvocationFrame(invocation);
    return true;
}

Value VM::taskIteratorInit(ObjTask* task) {
    ObjList* state = GcHeap::get().allocate<ObjList>();
    state->vec.push_back(Value(task));
    return Value(state);
}

Value VM::taskIteratorNext(ObjTask* task) {
    auto* state = static_cast<TaskState*>(task->state);
    if (!state) JC2_THROW(RuntimeError, "Invalid task state.");
    if (state->failed) throw ValueException(state->error);
    if (state->done || state->cancelled) return Value::uninit();
    Value out = resumeTask(task, false, Value::none());
    if (state->failed) throw ValueException(state->error);
    if (state->done || state->cancelled) return Value::uninit();
    return out;
}

Value VM::makeIteratorState(const Value& iterObj) {
    Value rooted = iterObj;
    GcValueGuard iterGuard(rooted);
    ObjList* state = GcHeap::get().allocate<ObjList>();
    GcObjGuard stateGuard(state);
    state->vec.push_back(rooted);
    if (iterObj.isInstance() && iterObj.asInstance()->c_nativeNext) {
        state->vec.push_back(Value::none());
    } else {
        auto [nextMethod, nextOwner] = findDunder(iterObj, DUNDER_NEXT);
        if (!nextMethod) JC2_THROW(RuntimeError, "Iterator missing __next__ method.");
        state->vec.push_back(Value(nextMethod));
        state->vec.push_back(Value(nextOwner));
    }
    return Value(state);
}

Value VM::execute(const Chunk& mainChunk, int localCount, const std::string& sourceFile) {
    struct CompiledMarkUpdater {
        VM* vm;
        ~CompiledMarkUpdater() { vm->compiledMark = vm->compiledFunctions.size(); }
    } compiledMarkUpdater{this};

    const int depth = scriptExecuteDepth++;
    struct ScriptDepthGuard {
        int& depth;
        ~ScriptDepthGuard() { --depth; }
    } depthGuard{scriptExecuteDepth};

    int scriptFnIdx;
    if (depth < static_cast<int>(scriptFnSlots.size())) {
        scriptFnIdx = scriptFnSlots[static_cast<size_t>(depth)];
    } else {
        auto fn = std::make_shared<CompiledFunction>();
        fn->name = "<script>";
        scriptFnIdx = static_cast<int>(compiledFunctions.size());
        compiledFunctions.push_back(fn);
        scriptFnSlots.push_back(scriptFnIdx);
    }

    // A reused script slot must never execute machine code compiled for a
    // previous chunk. Clear only this slot; other functions stay warm.
    jitEntryPoints.erase(scriptFnIdx);
    jitCompiledCode.erase(scriptFnIdx);
    osrEntryPoints.erase(scriptFnIdx);
    osrCompiledCode.erase(scriptFnIdx);

    auto mainFn = compiledFunctions[static_cast<size_t>(scriptFnIdx)];
    mainFn->name = "<script>";
    mainFn->chunk = mainChunk;
    mainFn->localCount = localCount;
    mainFn->arity = 0;
    mainFn->maxArity = 0;
    mainFn->callCount = 0;
    mainFn->sourceFile = sourceFile;

    // ★ 本次脚本的调用树里只要出现 YIELD，整段脚本都不进入 JIT：
    //   机器码无法表示挂起，JIT 帧之下的让出没有可恢复的机器状态。
    scriptCanSuspend = false;
    {
        size_t begin = compiledMark < compiledFunctions.size() ? compiledMark : 0;
        for (size_t idx = begin; idx < compiledFunctions.size() && !scriptCanSuspend; ++idx) {
            for (Instruction inst : compiledFunctions[idx]->chunk.code) {
                if (GET_OPCODE(inst) == OpCode::YIELD) { scriptCanSuspend = true; break; }
            }
        }
    }

    CallFrame mainFrame;
    mainFrame.function = mainFn.get();
    mainFrame.chunk = &mainFn->chunk;
    mainFrame.ip = 0;

    int newBase = 0;
    if (frameCount > 0) {
        CallFrame* prev = &frames[frameCount - 1];
        newBase = prev->registerBase + prev->function->localCount + prev->function->refCount;
    }
    int newTotalCount = mainFn->localCount + mainFn->refCount;
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    mainFrame.registerBase = newBase;
    mainFrame.returnRegister = 0;
    mainFrame.deferBase = static_cast<int>(deferStack.size());

    // Give <script> the same bytecode-closure shape as ordinary functions so
    // OSR/Tier 2 conditions and GET_CURRENT_CLOSURE are consistent.
    auto* scriptClosure = GcHeap::get().allocate<ObjClosure>(
        std::vector<std::string>{}, std::vector<bool>{}, "<script>", nullptr);
    scriptClosure->compiledFnIndex = scriptFnIdx;
    scriptClosure->owner_class = nullptr;
    GcObjGuard scriptGuard(scriptClosure);
    mainFrame.closure = scriptClosure;

    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();

    int targetDepth = frameCount;
    profileFrameStart(&mainFrame);
    frames[frameCount++] = mainFrame;

    auto* mainTask = GcHeap::get().allocate<ObjTask>();
    auto* mainTaskState = new TaskState();
    mainTaskState->started = true;
    mainTaskState->label = "<script>";
    mainTask->state = mainTaskState;
    GcObjGuard mainTaskGuard(mainTask);
    runningTask = mainTask;
    this->mainTaskRef = mainTask;
    taskRootDepth = targetDepth;
    taskYielded = false;
    taskYieldValue = Value::none();

    try {
        Value res = run(targetDepth);
        if (taskYielded) {
            taskYielded = false;
            while (!mainTaskState->done && !mainTaskState->failed && !mainTaskState->cancelled) {
                resumeTask(mainTask, false, Value::none());
            }
        }
        if (mainTaskState->done) res = mainTaskState->result;
        this->mainTaskRef = nullptr;
        runningTask = nullptr;
        frames[frameCount].selfContext = Value::none();
        frames[frameCount].classContext = Value::none();
        frames[frameCount].jitReturnSlot = Value::none();
        frames[frameCount].closure = nullptr;
        frames[frameCount].refParamsBase = -1;
        return res;
    } catch (ValueException& ex) {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= targetDepth) {
            exceptionHandlers.pop_back();
        }
        Value errVal = wrapException(nullptr, "Exception", ex.val);
        try { runDefersDownTo(frames[targetDepth].deferBase, &errVal); } catch (...) {}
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
        pendingCallRefs.clear();
        this->mainTaskRef = nullptr;
        throw ValueException(errVal);
    } catch (...) {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= targetDepth) {
            exceptionHandlers.pop_back();
        }
        try { runDefersDownTo(frames[targetDepth].deferBase); } catch (...) {}
        while (frameCount > targetDepth) {
            CallFrame* f = &frames[frameCount - 1];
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
        pendingCallRefs.clear();
        this->mainTaskRef = nullptr;
        throw;
    }
}

Value VM::run(int targetFrameDepth) {
    struct DepthRestorer {
        VM* vm;
        int prev;
        DepthRestorer(VM* v, int p) : vm(v), prev(p) {}
        ~DepthRestorer() { vm->currentTargetFrameDepth = prev; }
    } restorer(this, currentTargetFrameDepth);
    currentTargetFrameDepth = targetFrameDepth;

    CallFrame* frame = &frames[frameCount - 1];
    const Chunk* chunk = frame->chunk;
    const Instruction* code = chunk->code.data();
    Value* frameRegs = &registers[frame->registerBase];
    int ip = frame->ip;

    // 尾调用完成后从当前帧返回。正常尾调用与“尾调用被转成操作”共用这一条路径：
    // 返回 nullopt 表示已切回调用方帧，返回值表示 run 应当带着该值返回。
    auto finishTailReturn = [&](Value res) -> std::optional<Value> {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
            exceptionHandlers.pop_back();
        }
        closeUpvalues(frame->registerBase);
        int tailTargetReg = frame->returnRegister;
        bool tailIsInit = (frame->function && frame->function->name == "init");
        Value tailSelfCtx = frame->selfContext;
        int tailClearBase = frame->registerBase;
        int tailClearCount = frame->function->localCount + frame->function->refCount;
        for (int i = 0; i < tailClearCount; ++i) registers[tailClearBase + i] = Value::none();
        frame->jitReturnSlot = Value::none();
        frame->selfContext = Value::none();
        frame->classContext = Value::none();
        frameCount--;
        deliverToOperationOwner(res);
        if (frameCount <= targetFrameDepth) return res;
        frame = &frames[frameCount - 1];
        chunk = frame->chunk;
        code = chunk->code.data();
        frameRegs = &registers[frame->registerBase];
        ip = frame->ip;
        if (tailTargetReg >= 0) {
            if (tailIsInit) frameRegs[tailTargetReg] = tailSelfCtx.isNone() ? res : tailSelfCtx;
            else frameRegs[tailTargetReg] = res;
        }
        return std::nullopt;
    };
    
    // 提取 EXTRAARG 扩展操作数 (24-bit)
    #define FETCH_EXTRA() (code[ip++] >> 8)

    // 懒构建循环头标志：基于 CFG（dominator 回边）识别真正的循环头，
    // 避免把循环体内部的向后跳转（如 zombie 里 ty 循环退出后跳回 GET_SELF）误判为回边。
    #define ENSURE_OSR_LOOP_HEADERS() \
        do { \
            if (!chunk->osrLoopHeadersComputed) { \
                jit::BytecodeCFG _cfg; \
                _cfg.build(*chunk); \
                const_cast<Chunk*>(chunk)->osrLoopHeaderFlags.assign(chunk->code.size(), 0); \
                for (const auto& _blk : _cfg.blocks) { \
                    if (_blk.isLoopHeader && _blk.startIp >= 0 && _blk.startIp < static_cast<int>(chunk->code.size())) { \
                        const_cast<Chunk*>(chunk)->osrLoopHeaderFlags[_blk.startIp] = 1; \
                    } \
                } \
                const_cast<Chunk*>(chunk)->osrLoopHeadersComputed = true; \
            } \
        } while (0)

    // 获取物理寄存器或溢出槽 (Unified Address Space)
    #define getReg(idx) frameRegs[idx]

    // K-Bit 机制：解析寄存器或常量池索引 (按值返回，强制放入寄存器，消除内存间接访问)
    #define GET_RK(rk) (ISK(rk) ? ((rk) == ESCAPE_KBIT_CONST ? chunk->constants.data()[FETCH_EXTRA()] : chunk->constants.data()[INDEXK(rk)]) : ((rk) == ESCAPE_KBIT_REG ? frameRegs[FETCH_EXTRA()] : frameRegs[rk]))

    #define ATTEMPT_OSR(loopHeaderIp) \
        do { \
            if (scriptCanSuspend || runningTask != mainTaskRef) break; \
            void* osrEntry = osrEntryPoints[fnIdx][loopHeaderIp]; \
            if (osrEntry) { \
                if (g_profile) std::cout << "[JIT] Executing OSR machine code from IP: " << loopHeaderIp << "\n"; \
                typedef uint64_t (*JitFunc)(Value*); \
                JitFunc func = reinterpret_cast<JitFunc>(osrEntry); \
                jit::g_jc2_jit_deoptimized = false; \
                uint64_t retBits = func(frameRegs); \
                if (jit::g_jc2_jit_deoptimized) { \
                    if (g_profile) std::cout << "[JIT] OSR Deoptimized! Falling back to interpreter at IP: " << frame->ip << "\n"; \
                    jit::g_jc2_jit_deoptimized = false; \
                    ip = frame->ip; \
                    osrTriggered = true; \
                    if (frame->ip >= 0 && frame->ip < (int)chunk->typeFeedback.size()) { \
                        const_cast<Chunk*>(chunk)->typeFeedback[frame->ip] |= 0x80; \
                    } \
                    osrEntryPoints[fnIdx][loopHeaderIp] = nullptr; \
                    osrCompiledCode[fnIdx].erase(loopHeaderIp); \
                    const_cast<Chunk*>(chunk)->osrCounters[op_ip] = 0; \
                    if (jit::g_jit_pending_exception) { \
                        jit::g_jit_pending_exception = 0; \
                        Value exVal = jit_exception_value; \
                        jit_exception_value = Value::none(); \
                        throw ValueException(exVal); \
                    } \
                } else { \
                    if (g_profile) std::cout << "[JIT] OSR Execution completed successfully.\n"; \
                    Value res = Value::fromRawBits(retBits); \
                    runDefersDownTo(frame->deferBase); \
                    while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) { \
                        exceptionHandlers.pop_back(); \
                    } \
                    closeUpvalues(frame->registerBase); \
                    int targetReg = frame->returnRegister; \
                    bool isInit = (frame->function && frame->function->name == "init"); \
                    Value selfCtx = frame->selfContext; \
                    profileFrameEnd(frame); \
                    int clearBase = frame->registerBase; \
                    int clearCount = frame->function->localCount + frame->function->refCount; \
                    for (int i = 0; i < clearCount; ++i) { \
                        registers[clearBase + i] = Value::none(); \
                    } \
                    frame->jitReturnSlot = Value::none(); \
                    frame->selfContext = Value::none(); \
                    frame->classContext = Value::none(); \
                    frameCount--; \
                    if (frameCount <= targetFrameDepth) return res; \
                    frame = &frames[frameCount - 1]; \
                    chunk = frame->chunk; \
                    code = chunk->code.data(); \
                    frameRegs = &registers[frame->registerBase]; \
                    ip = frame->ip; \
                    if (targetReg >= 0) { \
                        if (isInit) getReg(targetReg) = selfCtx.isNone() ? res : selfCtx; \
                        else getReg(targetReg) = res; \
                    } \
                    osrTriggered = true; \
                } \
            } \
        } while(0)

    int prevLine = -1;
    int lastBrokenLine = -1;
    int pendingKwArgc = 0;
    int interruptPollCountdown = 0;

    auto scheduleDunderFrame = [&](const Value& self, ObjClosure* method, ObjClass* owner,
                                   std::vector<Value> args, int dst,
                                   ProtocolContinuation continuation) {
        int depth = -1;
        frame->ip = ip;
        if (!scheduleProtocolDunder(self, method, owner, std::move(args), dst,
                                    continuation, depth)) {
            return false;
        }
        frame = &frames[depth];
        chunk = frame->chunk;
        code = chunk->code.data();
        frameRegs = &registers[frame->registerBase];
        ip = frame->ip;
        return true;
    };

    auto scheduleOrderFallback = [&](const Value& self, ObjClosure* method, ObjClass* owner,
                                     const Value& arg, int dst, int resumeIp) {
        int depth = -1;
        frame->ip = ip;
        if (!scheduleProtocolDunder(self, method, owner, {arg}, dst,
                                    ProtocolContinuation::OrderFallback, depth,
                                    resumeIp, -1)) {
            return false;
        }
        frame = &frames[depth];
        chunk = frame->chunk;
        code = chunk->code.data();
        frameRegs = &registers[frame->registerBase];
        ip = frame->ip;
        return true;
    };

    auto scheduleComparePredicate = [&](const Value& vb, const Value& vc, int dst, int op) {
        auto schedule = [&](const Value& self, ObjClosure* method, ObjClass* owner,
                            const Value& arg, int sign) {
            int depth = -1;
            frame->ip = ip;
            if (!scheduleProtocolDunder(self, method, owner, {arg}, dst,
                                        ProtocolContinuation::ComparePredicate, depth,
                                        -1, -1, sign, 0, nullptr, op)) {
                return false;
            }
            frame = &frames[depth];
            chunk = frame->chunk;
            code = chunk->code.data();
            frameRegs = &registers[frame->registerBase];
            ip = frame->ip;
            return true;
        };
        if (vb.isInstance()) {
            auto [m, owner] = findDunder(vb, DUNDER_CMP);
            if (m && m->isBytecode() && schedule(vb, m, owner, vc, 1)) return true;
        }
        if (vc.isInstance()) {
            auto [m, owner] = findDunder(vc, DUNDER_RCMP);
            if (m && m->isBytecode() && schedule(vc, m, owner, vb, 1)) return true;
            auto [m2, o2] = findDunder(vc, DUNDER_CMP);
            if (m2 && m2->isBytecode() && schedule(vc, m2, o2, vb, -1)) return true;
        }
        return false;
    };

    // Scheduled __next__ raised StopIteration: pop its frame and resume the
    // caller with an exhausted iterator marker.
    // Unwind to the nearest scheduled protocol frame and consume its exception.
    // The exception may originate in a nested helper called by the dunder;
    // only the dunder frame itself owns the protocol continuation.
    auto popProtocolFrame = [&](ProtocolContinuation wanted) -> bool {
        int target = -1;
        for (int i = frameCount - 1; i >= targetFrameDepth; --i) {
            if (frames[i].continuation == wanted) { target = i; break; }
        }
        if (target < 0) return false;
        int resumeIp = frames[target].continuationResumeIp;
        int resumeRegister = frames[target].continuationResumeRegister;
        for (int i = frameCount - 1; i >= target; --i) {
            CallFrame* f = &frames[i];
            runDefersDownTo(f->deferBase);
            while (!exceptionHandlers.empty() &&
                   exceptionHandlers.back().frameIndex >= i) {
                exceptionHandlers.pop_back();
            }
            closeUpvalues(f->registerBase);
            profileFrameEnd(f);
            int clearBase = f->registerBase;
            int clearCount = f->function->localCount + f->function->refCount;
            for (int k = 0; k < clearCount; ++k) {
                registers[clearBase + k] = Value::none();
            }
            f->selfContext = Value::none();
            f->classContext = Value::none();
            f->jitReturnSlot = Value::none();
            f->closure = nullptr;
            f->refParamsBase = -1;
            frameCount--;
        }
        if (frameCount <= targetFrameDepth) return false;
        frame = &frames[frameCount - 1];
        chunk = frame->chunk;
        code = chunk->code.data();
        frameRegs = &registers[frame->registerBase];
        ip = frame->ip;
        if (wanted == ProtocolContinuation::GetAttr) {
            suppressGetattrOp = resumeIp;
            frame->ip = resumeIp;
            ip = resumeIp;
        } else if (wanted == ProtocolContinuation::HasAttrNoThrow) {
            getReg(resumeRegister) = Value(false);
        } else {
            getReg(resumeRegister) = Value::uninit();
        }
        return true;
    };

    while (true) {
        try {
            while (true) {
                if (frame->operation) {
                    auto operation = frame->operation;
                    Value input = frame->operationResult ? *frame->operationResult : Value::none();
                    frame->operationResult.reset();
                    Step step = operation->resume(input);
                    if (step.kind == StepKind::Done) {
                        if (operation->sink == OperationSink::FrameReturn) {
                            frame->operation.reset();
                            auto tailResult = finishTailReturn(step.value);
                            if (tailResult) return *tailResult;
                            continue;
                        }
                        if (operation->sinkRegister >= 0) {
                            getReg(operation->sinkRegister) = step.value;
                        }
                        frame->operation.reset();
                        ip = operation->resumeIp;
                        frame->ip = ip;
                        continue;
                    }
                    if (step.callee) {
                        Invocation invocation;
                        invocation.fnIdx = step.callee->compiledFnIndex;
                        invocation.closure = step.callee;
                        invocation.self = step.callSelf;
                        invocation.args = std::move(step.args);
                        invocation.sink = ReturnSink{ReturnSink::Kind::Register, -1};
                        int depth = pushInvocationFrame(invocation);
                        frame = &frames[depth];
                        chunk = frame->chunk;
                        code = chunk->code.data();
                        frameRegs = &registers[frame->registerBase];
                        ip = frame->ip;
                        continue;
                    }
                    auto [method, owner] = findDunder(step.receiver, step.method);
                    if (!method || !method->isBytecode()) {
                        JC2_THROW(RuntimeError, "Dunder '" + step.method + "' is not callable.");
                    }
                    Invocation invocation;
                    invocation.fnIdx = method->compiledFnIndex;
                    invocation.closure = method;
                    invocation.self = step.receiver;
                    invocation.ownerClass = Value(owner);
                    invocation.args = std::move(step.args);
                    int depth = pushInvocationFrame(invocation);
                    frame = &frames[depth];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    continue;
                }
                int currentLine = (ip < static_cast<int>(chunk->lines.size())) ? chunk->lines[ip] : 0;
                if (currentLine != prevLine) {
                    prevLine = currentLine;
                    lastBrokenLine = -1;
                }

                bool breakHit = g_autoDebug;
                
                if (!breakHit && currentLine > 0 && currentLine != lastBrokenLine) {
                    if (breakpoints.count(currentLine)) {
                        breakHit = true;
                        std::cout << jc::col(jc::Ansi::BRIGHT_YELLOW) << "=== Breakpoint Hit at Line " << currentLine << " ===" << jc::col(jc::Ansi::RESET) << "\n";
                    }
                }
                
                if (!breakHit && !watchpoints.empty()) {
                    int maxRegs = frame->function ? (frame->function->localCount + frame->function->refCount) : 0;
                    int locals = frame->function ? frame->function->localCount : 0;
                    for (const auto& wp : watchpoints) {
                        if (wp.reg >= 0 && wp.reg < maxRegs) {
                            Value v = (wp.reg < locals) ? registers[frame->registerBase + wp.reg] : registers[frame->refParamsBase + (wp.reg - locals)];
                            bool cond = false;
                            if (v.isFloat() || v.isInt32()) {
                                double d = v.isFloat() ? v.asFloatRaw() : v.asInt32();
                                if (wp.op == "==") cond = (d == wp.val);
                                else if (wp.op == "!=") cond = (d != wp.val);
                                else if (wp.op == ">") cond = (d > wp.val);
                                else if (wp.op == "<") cond = (d < wp.val);
                                else if (wp.op == ">=") cond = (d >= wp.val);
                                else if (wp.op == "<=") cond = (d <= wp.val);
                            }
                            if (cond) {
                                breakHit = true;
                                std::cout << jc::col(jc::Ansi::BRIGHT_YELLOW) << "=== Watchpoint Hit: R(" << wp.reg << ") " << wp.op << " " << wp.val << " ===" << jc::col(jc::Ansi::RESET) << "\n";
                                break;
                            }
                        }
                    }
                }

                if (breakHit) {
                    lastBrokenLine = currentLine;
                    g_autoDebug = true;
                    std::cout << "\n";
                    chunk->disassembleInstruction(ip);
                    while (true) {
                        std::cout << jc::col(jc::Ansi::BRIGHT_CYAN) << "(debug) " << jc::col(jc::Ansi::RESET);
                        std::string line;
                        if (!std::getline(std::cin, line)) std::exit(1);
                        
                        if (line.empty() || line == "s" || line == "step") {
                            break;
                        } else if (line == "c" || line == "continue") {
                            g_autoDebug = false;
                            break;
                        } else if (line == "detach") {
                            g_autoDebug = false;
                            breakpoints.clear();
                            watchpoints.clear();
                            break;
                        } else if (line == "q" || line == "quit") {
                            g_autoDebug = false;
                            breakpoints.clear();
                            watchpoints.clear();
                            throw EngineInterruptError();
                        } else if (line == "h" || line == "help") {
                            std::cout << "Debugger Commands:\n"
                                      << "  h, help                 Show this help message\n"
                                      << "  s, step                 Step to the next instruction\n"
                                      << "  c, continue             Continue execution until next breakpoint\n"
                                      << "  detach                  Disable debugger and continue execution\n"
                                      << "  b <line>, break <line>  Set a breakpoint at <line>\n"
                                      << "  break if R(<r>) <op> <v> Set a conditional breakpoint (e.g., break if R(0) > 5)\n"
                                      << "  clear breaks            Clear all breakpoints and watchpoints\n"
                                      << "  p <expr>                Evaluate and print expression (or R(x))\n"
                                      << "  r, regs                 Show all registers in current frame\n"
                                      << "  g, globals              Show all global variables\n"
                                      << "  bt, backtrace           Show call stack\n"
                                      << "  q, quit                 Terminate debugger and return to REPL\n";
                        } else if (line.substr(0, 8) == "break if") {
                            int reg; char opStr[3]; double val;
                            if (sscanf(line.c_str(), "break if R(%d) %2s %lf", &reg, opStr, &val) == 3) {
                                watchpoints.push_back({reg, opStr, val});
                                std::cout << "Condition breakpoint added: R(" << reg << ") " << opStr << " " << val << "\n";
                            } else {
                                std::cout << "Invalid format. Use: break if R(x) > 5\n";
                            }
                        } else if (line.substr(0, 6) == "break " || line.substr(0, 2) == "b ") {
                            try {
                                int ln = std::stoi(line.substr(line.find(' ') + 1));
                                breakpoints.insert(ln);
                                std::cout << "Breakpoint added at line " << ln << "\n";
                            } catch (...) {
                                std::cout << "Invalid line number.\n";
                            }
                        } else if (line == "clear breaks") {
                            breakpoints.clear();
                            watchpoints.clear();
                            std::cout << "All breakpoints and watchpoints cleared.\n";
                        } else if (line.substr(0, 2) == "p ") {
                            std::string expr = line.substr(2);
                            size_t pos = 0;
                            while ((pos = expr.find("R(", pos)) != std::string::npos) {
                                expr.replace(pos, 2, "__dbg_reg(");
                                pos += 10;
                            }
                            if (helpers::evalCallback) {
                                currentDebuggerFrame = frame;
                                bool prevDebug = g_autoDebug;
                                g_autoDebug = false;
                                try {
                                    Value res = helpers::evalCallback(expr);
                                    std::cout << res << "\n";
                                } catch (const std::exception& e) {
                                    std::cout << "Error: " << e.what() << "\n";
                                }
                                g_autoDebug = prevDebug;
                                currentDebuggerFrame = nullptr;
                            } else {
                                std::cout << "Eval not available.\n";
                            }
                        } else if (line == "r" || line == "regs") {
                            int params = frame->function ? frame->function->maxArity : 0;
                            int locals = frame->function ? frame->function->localCount : 0;
                            int refs = frame->function ? frame->function->refCount : 0;
                            
                            std::cout << "Registers (Total: " << (locals + refs) << "):\n";
                            for (int i = 0; i < locals; ++i) {
                                std::string group = "Local";
                                if (i < params) group = "Param";
                                else if (i >= 128) group = "Spill";
                                
                                Value v = registers[frame->registerBase + i];
                                std::cout << "  [" << std::setw(5) << group << "] R(" << i << ") = " 
                                          << std::left << std::setw(15) << getTypeName(v) << " " << v << "\n";
                            }
                            for (int i = 0; i < refs; ++i) {
                                Value v = registers[frame->refParamsBase + i];
                                std::cout << "  [ Ref  ] R(" << (locals + i) << ") = " 
                                          << std::left << std::setw(15) << getTypeName(v) << " " << v << "\n";
                            }
                        } else if (line == "g" || line == "globals") {
                            for (const auto& [k, v] : globalNames) {
                                if (k.length() >= 2 && k[0] == '_' && k[1] == '_') continue;
                                std::cout << "  " << k << " = " << globals[v] << "\n";
                            }
                        } else if (line == "bt" || line == "backtrace") {
                            std::cout << buildStackTrace();
                        } else {
                            std::cout << "Unknown command. Type 'h' or 'help' for a list of commands.\n";
                        }
                    }
                }
                if (g_profile) frame->instructionCount++;
                int op_ip = ip; // ★ 记录当前指令的真实偏移量，用于 Profiling
                Instruction instruction = code[ip++];
                OpCode op = static_cast<OpCode>(instruction & 0xFF);
                
                int a = (instruction >> 8) & 0xFF;
                int b = (instruction >> 16) & 0xFF;
                int c = instruction >> 24;
                int bx = instruction >> 16;
                int sbx = bx - 0x7FFF;
                int sax = static_cast<int>(instruction >> 8) - 0x7FFFFF;
                int ax = instruction >> 8;

                switch (op) {
            case OpCode::MOVE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                getReg(a) = getReg(b);
                break;
            }
            case OpCode::LOADK: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                getReg(a) = chunk->constants.data()[bx];
                break;
            }
            case OpCode::LOAD_NONE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                getReg(a) = Value::none();
                break;
            }
            case OpCode::LOAD_BOOL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                getReg(a) = Value(b != 0);
                break;
            }
            case OpCode::GET_GLOBAL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[bx]);
                if (ic.cachedGlobalSlot >= 0) {
                    getReg(a) = globals.data()[ic.cachedGlobalSlot];
                } else if (ic.cachedGlobalSlot == -2) {
                    if (frame->classContext.isNone()) JC2_THROW(RuntimeError, "'class' accessed outside of context.");
                    getReg(a) = frame->classContext;
                } else {
                    const std::string& name = chunk->constants.data()[ic.nameIdx].asString();
                    if (name == "<class>") {
                        ic.cachedGlobalSlot = -2;
                        if (frame->classContext.isNone()) JC2_THROW(RuntimeError, "'class' accessed outside of context.");
                        getReg(a) = frame->classContext;
                        break;
                    }
                    auto it = globalNames.find(name);
                    if (it != globalNames.end()) {
                        ic.cachedGlobalSlot = it->second;
                        getReg(a) = globals.data()[it->second];
                    } else {
                        Value builtinVal = getBuiltinValue(name);
                        if (builtinVal.isNone()) builtinVal = getBuiltinClosure(name);
                        if (!builtinVal.isNone()) {
                            int newSlot = static_cast<int>(globals.size());
                            globalNames[name] = newSlot;
                            globals.push_back(builtinVal);
                            globalsDataPtr = globals.data();
                            clearAllGlobalICs();
                            ic.cachedGlobalSlot = newSlot;
                            getReg(a) = builtinVal;
                        } else {
                            if (name == "<namespace>") JC2_THROW(RuntimeError, "'namespace' accessed outside of context.");
                            JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
                        }
                    }
                }
                break;
            }
            case OpCode::SET_GLOBAL:
            case OpCode::SET_GLOBAL_REF:
            case OpCode::DEFINE_CONST_GLOBAL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[bx]);
                Value val = getReg(a);

                if (ic.cachedGlobalSlot >= 0 && op == OpCode::SET_GLOBAL) {
                    globals.data()[ic.cachedGlobalSlot] = val;
                    break;
                }

                const std::string& name = chunk->constants.data()[ic.nameIdx].asString();
                if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
                if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
                
                if (constGlobals.count(name) && op != OpCode::DEFINE_CONST_GLOBAL) {
                    JC2_THROW(RuntimeError, "Cannot modify const variable '" + name + "'.");
                }
                if (op == OpCode::DEFINE_CONST_GLOBAL && constGlobals.count(name)) {
                    JC2_THROW(RuntimeError, "Cannot redefine const variable '" + name + "'.");
                }
                if (op == OpCode::SET_GLOBAL_REF) {
                    if (globalNames.find(name) == globalNames.end() && nativeBuiltins.find(name) == nativeBuiltins.end() && builtinValues.find(name) == builtinValues.end()) {
                        JC2_THROW(RuntimeError, "Undefined variable '" + name + "'.");
                    }
                }

                if (ic.cachedGlobalSlot != -1) {
                    globals.data()[ic.cachedGlobalSlot] = val;
                } else {
                    auto it = globalNames.find(name);
                    if (it != globalNames.end()) {
                        ic.cachedGlobalSlot = it->second;
                        globals.data()[it->second] = val;
                    } else {
                        int newSlot = static_cast<int>(globals.size());
                        globalNames[name] = newSlot;
                        globals.push_back(val);
                        globalsDataPtr = globals.data();
                        clearAllGlobalICs();
                        ic.cachedGlobalSlot = newSlot;
                    }
                }
                
                if (op == OpCode::DEFINE_CONST_GLOBAL) {
                    constGlobals.insert(name);
                }
                break;
            }
            case OpCode::DELETE_GLOBAL: {
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                const std::string& name = chunk->constants.data()[bx].asString();
                if (name == "<class>") JC2_THROW(SyntaxError, "cannot delete context keyword 'class'.");
                if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot delete context keyword 'namespace'.");
                if (constGlobals.count(name)) {
                    JC2_THROW(RuntimeError, "Cannot delete const variable '" + name + "'.");
                }
                auto it = globalNames.find(name);
                if (it != globalNames.end()) {
                    globals[it->second] = Value::none();
                    globalNames.erase(it);
                    clearAllGlobalICs();
                } else {
                    JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
                }
                break;
            }
            case OpCode::IS_UNINIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                getReg(a) = Value(getReg(b).isUninit());
                break;
            }
            case OpCode::CHECK_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                if (getReg(b).isUninit()) {
                    std::string name;
                    if (c > 0 && static_cast<size_t>(c - 1) < chunk->constants.size()) {
                        const Value& nameVal = chunk->constants[c - 1];
                        if (nameVal.isString()) name = nameVal.asString();
                    }
                    if (name.empty())
                        JC2_THROW(RuntimeError, "Variable is used before its assignment.");
                    JC2_THROW(RuntimeError, "Variable '" + name + "' is used before its assignment.");
                }
                getReg(a) = getReg(b);
                break;
            }
            case OpCode::CLOSURE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                        
                int fnIdx = static_cast<int>(std::round(chunk->constants.data()[bx].asFloat()));
                if (fnIdx < 0 || fnIdx >= static_cast<int>(compiledFunctions.size()))
                    JC2_THROW(RuntimeError, "Invalid function index.");

                auto& fn = compiledFunctions[fnIdx];
                auto closure = GcHeap::get().allocate<ObjClosure>(
                    std::vector<std::string>{}, std::vector<bool>{}, fn->name, nullptr
                );
                GcObjGuard closureGuard(closure);
                closure->compiledFnIndex = fnIdx;

                if (!fn->upvalues.empty()) {
                    closure->upvalueCount = static_cast<int>(fn->upvalues.size());
                    closure->upvalues = new ObjUpVal*[closure->upvalueCount];
                    for (int i = 0; i < closure->upvalueCount; ++i) closure->upvalues[i] = nullptr; // ★ 初始化为空指针，防止 GC 追踪野指针
                    for (int i = 0; i < closure->upvalueCount; ++i) {
                        auto& uv = fn->upvalues[i];
                        if (uv.isRef) {
                            if (uv.isLocal) {
                                if (uv.isRefParam) {
                                    closure->upvalues[i] = static_cast<ObjUpVal*>(
                                        registers[frame->refParamsBase + uv.index].asObj());
                                } else {
                                    closure->upvalues[i] = captureUpvalue(frame->registerBase + uv.index);
                                }
                            } else {
                                if (frame->closure && uv.index < frame->closure->upvalueCount)
                                    closure->upvalues[i] = frame->closure->upvalues[uv.index];
                                else {
                                    auto dummy = GcHeap::get().allocate<ObjUpVal>();
                                    dummy->closed = Value::none();
                                    dummy->location = &dummy->closed;
                                    closure->upvalues[i] = dummy;
                                }
                            }
                        } else {
                            auto dummy = GcHeap::get().allocate<ObjUpVal>();
                            if (uv.isExplicitState) {
                                dummy->closed = Value::uninit();
                            } else if (uv.isLocal) {
                                if (uv.isRefParam) {
                                    dummy->closed = readUpvalue(static_cast<ObjUpVal*>(registers[frame->refParamsBase + uv.index].asObj()));
                                } else {
                                    dummy->closed = getReg(uv.index);
                                }
                            } else {
                                if (frame->closure && uv.index < frame->closure->upvalueCount) {
                                    dummy->closed = readUpvalue(frame->closure->upvalues[uv.index]);
                                } else if (uv.isGlobal) {
                                    dummy->closed = getGlobalChecked(uv.name);
                                } else {
                                    dummy->closed = Value::none();
                                }
                            }
                            dummy->location = &dummy->closed;
                            closure->upvalues[i] = dummy;
                        }
                    }
                }
                        
                int capturedFnIdx = fnIdx;
                VM* vm = this;
                Value currentSelf = frame->selfContext;
                Value currentClass = frame->classContext;
                closure->nativeFn = std::make_any<NativeCallable>(
                    [vm, capturedFnIdx, closure, currentSelf, currentClass](const std::vector<Value>& args) -> Value {
                        Value s = !helpers::nativeSelfStack.empty() ? helpers::nativeSelfStack.back() : currentSelf;
                        Value c = !helpers::nativeClassStack.empty() ? helpers::nativeClassStack.back() : currentClass;
                        
                        auto& fnDef = vm->compiledFunctions[capturedFnIdx];
                        
                        std::vector<Value> actualArgs = args;
                        int totalArgc = static_cast<int>(actualArgs.size());

                        if (!fnDef->restName.empty()) {
                            int fixedMax = fnDef->maxArity;
                            if (totalArgc < fnDef->arity) {
                                JC2_THROW(RuntimeError, "'" + fnDef->name + "' requires at least " + std::to_string(fnDef->arity) + " arguments.");
                            }
                            ObjList* restList = GcHeap::get().allocate<ObjList>();
                            if (totalArgc > fixedMax) {
                                int restCount = totalArgc - fixedMax;
                                restList->vec.resize(restCount);
                                for (int j = 0; j < restCount; j++) {
                                    restList->vec[j] = actualArgs[fixedMax + j];
                                }
                                actualArgs.resize(fixedMax);
                            }
                            while (actualArgs.size() < static_cast<size_t>(fixedMax)) actualArgs.push_back(Value::uninit());
                            actualArgs.push_back(Value(restList));
                        } else {
                            if (totalArgc < fnDef->arity || totalArgc > fnDef->maxArity) {
                                JC2_THROW(RuntimeError, "'" + fnDef->name + "' expects " + std::to_string(fnDef->arity) + " to " + std::to_string(fnDef->maxArity) + " arguments, got " + std::to_string(totalArgc) + ".");
                            }
                            while (actualArgs.size() < static_cast<size_t>(fnDef->maxArity)) actualArgs.push_back(Value::uninit());
                        }

                        CallFrame newFrame;
                        newFrame.function = fnDef.get();
                        newFrame.chunk = &fnDef->chunk;
                        newFrame.ip = 0;
                        int newBase = vm->frames[vm->frameCount - 1].registerBase + vm->frames[vm->frameCount - 1].function->localCount + vm->frames[vm->frameCount - 1].function->refCount;
                        int newTotalCount = fnDef->localCount + fnDef->refCount;
                        PendingFrameGuard pfg(vm, newBase, newTotalCount);

                        newFrame.registerBase = newBase;
                        newFrame.returnRegister = 0;
                        newFrame.closure = closure;
                        newFrame.selfContext = s;
                        newFrame.classContext = c;
                        
                        for (size_t i = 0; i < actualArgs.size(); ++i) {
                            vm->registers[newFrame.registerBase + i] = actualArgs[i];
                        }
                        for (int i = static_cast<int>(actualArgs.size()); i < fnDef->localCount; ++i) {
                            vm->registers[newFrame.registerBase + i] = Value::none();
                        }
                        
                        vm->populateRefParams(newFrame, fnDef.get());
                        vm->profileFrameStart(&newFrame);
                        vm->frames[vm->frameCount++] = newFrame;
                        
                        int targetDepth = vm->frameCount - 1;
                        try {
                            return vm->run(targetDepth);
                        } catch (...) {
                            while (vm->frameCount > targetDepth) {
                                CallFrame* f = &vm->frames[vm->frameCount - 1];
                                vm->profileFrameEnd(f);
                                int clearBase = f->registerBase;
                                int clearCount = f->function->localCount + f->function->refCount;
                                for (int i = 0; i < clearCount; ++i) {
                                    vm->registers[clearBase + i] = Value::none();
                                }
                                f->selfContext = Value::none();
                                f->classContext = Value::none();
                                f->jitReturnSlot = Value::none();
                                f->closure = nullptr;
                                f->refParamsBase = -1;
                                vm->frameCount--;
                            }
                            throw;
                        }
                    }
                );

                closure->paramNames = fn->paramNames;
                closure->isRef = fn->paramIsRef;
                closure->isConst = fn->paramIsConst;
                int defaultLimit = fn->maxArity;
                for (int j = fn->arity; j < defaultLimit; ++j) {
                    closure->defaultValues.push_back(Value::uninit());
                }
                closure->restName = fn->restName;
                closure->kwargNames = fn->kwargNames;
                closure->kwargIsRef = fn->kwargIsRef;
                closure->kwargIsConst = fn->kwargIsConst;
                closure->kwargHasDefault = fn->kwargHasDefault;
                closure->kwargsName = fn->kwargsName;
                closure->owner_class = frame->closure ? frame->closure->owner_class : nullptr;
                
                if (!fn->paramTypeRegs.empty()) {
                    closure->paramTypesCount = static_cast<int>(fn->paramTypeRegs.size());
                    closure->paramTypes = new Value[closure->paramTypesCount];
                    for (int i = 0; i < closure->paramTypesCount; ++i) {
                        int reg = fn->paramTypeRegs[i];
                        closure->paramTypes[i] = (reg != -1) ? getReg(reg) : Value::none();
                    }
                }
                if (fn->returnTypeReg != -1) {
                    closure->returnType = getReg(fn->returnTypeReg);
                }
                
                getReg(a) = Value(closure);
                break;
            }
            case OpCode::GET_UPVAL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (!frame->closure || b >= frame->closure->upvalueCount)
                    errInvalidUpvalueIndex();
                Value value = readUpvalue(frame->closure->upvalues[b]);
                if (c != 0 && value.isUninit())
                    JC2_THROW(RuntimeError, "Variable is used before its assignment.");
                getReg(a) = value;
                break;
            }
            case OpCode::SET_UPVAL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (!frame->closure || b >= frame->closure->upvalueCount)
                    errInvalidUpvalueIndex();
                writeUpvalue(frame->closure->upvalues[b], getReg(a));
                break;
            }
            case OpCode::GET_REF_PARAM: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                if (frame->refParamsBase == -1) errInvalidRefParamIndex();
                getReg(a) = readUpvalue(static_cast<ObjUpVal*>(registers[frame->refParamsBase + bx].asObj()));
                break;
            }
            case OpCode::SET_REF_PARAM: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                if (frame->refParamsBase == -1) errInvalidRefParamIndex();
                writeUpvalue(static_cast<ObjUpVal*>(registers[frame->refParamsBase + bx].asObj()), getReg(a));
                break;
            }
            case OpCode::PASS_REFS: {
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                const auto& sig = chunk->callSignatures.data()[bx];
                pendingCallRefs.clear();
                for (const auto& ref : sig.refs) {
                    uint8_t argIndex = ref.argIndex;
                    uint8_t sourceType = ref.sourceType;
                    uint32_t sourceRef = ref.sourceRef;

                    ObjUpVal* upval = nullptr;
                    switch (sourceType) {
                        case 1: {
                            std::string name = chunk->constants.data()[sourceRef].asString();
                            upval = GcHeap::get().allocate<ObjUpVal>();
                            auto it = globalNames.find(name);
                            if (it == globalNames.end()) {
                                Value builtinVal = getBuiltinValue(name);
                                if (builtinVal.isNone()) builtinVal = getBuiltinClosure(name);
                                globalNames[name] = static_cast<uint32_t>(globals.size());
                                globals.push_back(builtinVal.isNone() ? Value::none() : builtinVal);
                                globalsDataPtr = globals.data();
                                clearAllGlobalICs();
                            }
                            upval->isGlobalRef = true;
                            upval->globalSlot = globalNames[name];
                            break;
                        }
                        case 2: {
                            upval = captureUpvalue(frame->registerBase + sourceRef);
                            break;
                        }
                        case 3: {
                            if (frame->closure && sourceRef < static_cast<uint32_t>(frame->closure->upvalueCount)) {
                                upval = frame->closure->upvalues[sourceRef];
                            }
                            break;
                        }
                        case 4: {
                            if (frame->refParamsBase != -1) {
                                upval = static_cast<ObjUpVal*>(registers[frame->refParamsBase + sourceRef].asObj());
                            }
                            break;
                        }
                    }
                    if (upval) pendingCallRefs.push_back({ argIndex, upval, ref.isConst });
                }
                break;
            }
            case OpCode::ADD: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; // Monomorphic Int32
                    int64_t res = static_cast<int64_t>(vb.asInt32()) + vc.asInt32();
                    if (res >= INT32_MIN && res <= INT32_MAX) { getReg(a) = Value::fromInt32(static_cast<int32_t>(res)); break; }
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                } else if (vb.isFloat() && vc.isFloat()) { 
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; // Monomorphic Double
                    getReg(a) = Value::fromFloat(vb.asFloatRaw() + vc.asFloatRaw()); break; 
                } else if (vb.isString() && vc.isString()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x04; // Monomorphic String
                    getReg(a) = Value(vb.asString() + vc.asString()); break;
                }
                if ((vb.isInt32() && vc.isFloat()) || (vb.isFloat() && vc.isInt32())) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x20; // Numeric Mixed (int↔double)
                } else {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80; // Megamorphic / Other
                }
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_ADD); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RADD); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb + vc;
                break;
            }
            case OpCode::SUB: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; // Monomorphic Int32
                    int64_t res = static_cast<int64_t>(vb.asInt32()) - vc.asInt32();
                    if (res >= INT32_MIN && res <= INT32_MAX) { getReg(a) = Value::fromInt32(static_cast<int32_t>(res)); break; }
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                } else if (vb.isFloat() && vc.isFloat()) { 
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; // Monomorphic Double
                    getReg(a) = Value::fromFloat(vb.asFloatRaw() - vc.asFloatRaw()); break; 
                }
                if ((vb.isInt32() && vc.isFloat()) || (vb.isFloat() && vc.isInt32())) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x20; // Numeric Mixed (int↔double)
                } else {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80; // Megamorphic / Other
                }
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_SUB); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RSUB); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb - vc;
                break;
            }
            case OpCode::MUL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; // Monomorphic Int32
                    int64_t res = static_cast<int64_t>(vb.asInt32()) * vc.asInt32();
                    if (res >= INT32_MIN && res <= INT32_MAX) { getReg(a) = Value::fromInt32(static_cast<int32_t>(res)); break; }
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                } else if (vb.isFloat() && vc.isFloat()) { 
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; // Monomorphic Double
                    getReg(a) = Value::fromFloat(vb.asFloatRaw() * vc.asFloatRaw()); break; 
                }
                if ((vb.isInt32() && vc.isFloat()) || (vb.isFloat() && vc.isInt32())) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x20; // Numeric Mixed (int↔double)
                } else {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80; // Megamorphic / Other
                }
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_MUL); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RMUL); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb * vc;
                break;
            }
            case OpCode::DIV: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; // Monomorphic Int32
                    int32_t num = vb.asInt32();
                    int32_t den = vc.asInt32();
                    if (den == 0) errDivByZero();
                    if (num % den == 0) {
                        if (num == -2147483648 && den == -1) {
                            const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                            getReg(a) = Value(BigInt(2147483648LL));
                        } else {
                            getReg(a) = Value::fromInt32(num / den);
                        }
                    } else {
                        const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Fraction Output
                        getReg(a) = Value(Fraction(BigInt(num), BigInt(den)));
                    }
                    break;
                } else if (vb.isFloat() && vc.isFloat()) { 
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; // Monomorphic Double
                    if (vc.asFloatRaw() == 0.0) errDivByZero();
                    getReg(a) = Value::fromFloat(vb.asFloatRaw() / vc.asFloatRaw()); break; 
                }
                if ((vb.isInt32() && vc.isFloat()) || (vb.isFloat() && vc.isInt32())) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x20; // Numeric Mixed (int↔double)
                } else {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80; // Megamorphic / Other
                }
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_DIV); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RDIV); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb / vc;
                break;
            }
            case OpCode::IDIV: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; // Monomorphic Int32
                    int32_t num = vb.asInt32();
                    int32_t den = vc.asInt32();
                    if (den == 0) errDivByZero();
                    if (num == -2147483648 && den == -1) { 
                        const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                        getReg(a) = Value(BigInt(2147483648LL)); 
                        break; 
                    }
                    getReg(a) = Value::fromInt32(num / den); break;
                } else if (vb.isFloat() && vc.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; // Monomorphic Double
                    if (vc.asFloatRaw() == 0.0) errDivByZero();
                    getReg(a) = Value::fromFloat(std::trunc(vb.asFloatRaw() / vc.asFloatRaw())); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80; // Megamorphic / Other
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_IDIV); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RIDIV); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = idivide(vb, vc);
                break;
            }
            case OpCode::MOD: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; // Monomorphic Int32
                    int32_t num = vb.asInt32();
                    int32_t den = vc.asInt32();
                    if (den == 0) errModByZero();
                    if (num == -2147483648 && den == -1) { getReg(a) = Value::fromInt32(0); break; }
                    getReg(a) = Value::fromInt32(num % den); break;
                } else if (vb.isFloat() && vc.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; // Monomorphic Double
                    if (vc.asFloatRaw() == 0.0) errModByZero();
                    getReg(a) = Value::fromFloat(std::fmod(vb.asFloatRaw(), vc.asFloatRaw())); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80; // Megamorphic / Other
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_MOD); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RMOD); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb % vc;
                break;
            }
            case OpCode::POW: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_POW); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RPOW); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb ^ vc;
                break;
            }
            case OpCode::LDIV: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_LDIV); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RLDIV); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = ldivide(vb, vc);
                break;
            }
            case OpCode::BAND: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value::fromInt32(vb.asInt32() & vc.asInt32()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_BITAND); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RBITAND); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb & vc;
                break;
            }
            case OpCode::BOR: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value::fromInt32(vb.asInt32() | vc.asInt32()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_BITOR); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RBITOR); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb | vc;
                break;
            }
            case OpCode::BXOR: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value::fromInt32(vb.asInt32() ^ vc.asInt32()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_BITXOR); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RBITXOR); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = bitXor(vb, vc);
                break;
            }
            case OpCode::SHL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    int32_t v = vb.asInt32();
                    int32_t shift = vc.asInt32();
                    if (shift >= 0 && shift < 31) {
                        int64_t res = static_cast<int64_t>(v) << shift;
                        if (res >= INT32_MIN && res <= INT32_MAX) {
                            getReg(a) = Value::fromInt32(static_cast<int32_t>(res)); break;
                        }
                    }
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_LSHIFT); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RLSHIFT); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb << vc;
                break;
            }
            case OpCode::SHR: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    int32_t v = vb.asInt32();
                    int32_t shift = vc.asInt32();
                    if (shift >= 0) {
                        if (shift < 31) { getReg(a) = Value::fromInt32(v >> shift); break; }
                        else { getReg(a) = Value::fromInt32(v < 0 ? -1 : 0); break; }
                    }
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_RSHIFT); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {vc}); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_RRSHIFT); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vc, meth, owner, {vb}); break; } }
                getReg(a) = vb >> vc;
                break;
            }
            case OpCode::UNM: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value vb = getReg(b);
                if (vb.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    int32_t v = vb.asInt32();
                    if (v == -2147483648) {
                        const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x10; // Overflow
                        getReg(a) = Value(BigInt(2147483648LL));
                    } else {
                        getReg(a) = Value::fromInt32(-v);
                    }
                    break;
                } else if (vb.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                    getReg(a) = Value(-vb.asFloatRaw()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_NEG); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {}); break; } }
                getReg(a) = -vb;
                break;
            }
            case OpCode::NOT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value& val = getReg(b);
                bool cond;
                if (val.isBool()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x08; cond = val.asBool(); }
                else if (val.isInt32()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; cond = val.asInt32() != 0; }
                else if (val.isFloat()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; cond = val.asFloatRaw() != 0.0 && !std::isnan(val.asFloatRaw()); }
                else { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                    if (val.isInstance()) {
                        auto [meth, owner] = findDunder(val, DUNDER_BOOL);
                        if (meth && scheduleDunderFrame(val, meth, owner, {}, a, ProtocolContinuation::NegatedTruthiness)) break;
                        cond = evaluateTruthiness(val);
                    } else cond = val.truthy(); }
                getReg(a) = Value(!cond);
                break;
            }
            case OpCode::BNOT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value vb = getReg(b);
                if (vb.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value::fromInt32(~vb.asInt32()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_BITNOT); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {}, a, ProtocolContinuation::None)) break; getReg(a) = callDunder(vb, meth, owner, {}); break; } }
                getReg(a) = ~vb;
                break;
            }
            case OpCode::TO_BOOL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value& val = getReg(b);
                bool cond;
                if (val.isBool()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x08; cond = val.asBool(); }
                else if (val.isInt32()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; cond = val.asInt32() != 0; }
                else if (val.isFloat()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; cond = val.asFloatRaw() != 0.0 && !std::isnan(val.asFloatRaw()); }
                else { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                    if (val.isInstance()) {
                        auto [meth, owner] = findDunder(val, DUNDER_BOOL);
                        if (meth && scheduleDunderFrame(val, meth, owner, {}, a, ProtocolContinuation::Truthiness)) break;
                        cond = evaluateTruthiness(val);
                    } else cond = val.truthy(); }
                getReg(a) = Value(cond);
                break;
            }
            case OpCode::EQ: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                else if (vb.isFloat() && vc.isFloat()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                else if (vb.isString() && vc.isString()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x04;
                else const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                
                if (vb.as_bits == vc.as_bits) {
                    getReg(a) = Value(!vb.isFloat() || !std::isnan(vb.asFloatRaw()));
                    break;
                }
                if (vb.isFloat() && vc.isFloat()) { getReg(a) = Value(vb.asFloatRaw() == vc.asFloatRaw()); break; }
                if (vb.isInt32() && vc.isInt32()) { getReg(a) = Value(false); break; }
                auto scheduleEq = [&](const Value& self, ObjClosure* meth, ObjClass* owner,
                                     const Value& other, ProtocolContinuation continuation) {
                    int depth = -1;
                    frame->ip = ip;
                    if (!scheduleProtocolDunder(self, meth, owner, {other}, a, continuation, depth)) return false;
                    frame = &frames[depth];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    return true;
                };
                if (vb.isInstance()) {
                    auto [meth, owner] = findDunder(vb, DUNDER_EQ);
                    if (meth) {
                        if (scheduleEq(vb, meth, owner, vc, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vb, meth, owner, {vc})));
                        break;
                    }
                }
                if (vc.isInstance()) {
                    auto [meth, owner] = findDunder(vc, DUNDER_EQ);
                    if (meth) {
                        if (scheduleEq(vc, meth, owner, vb, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vc, meth, owner, {vb})));
                        break;
                    }
                }
                if (scheduleComparePredicate(vb, vc, a, 0)) break;
                if (hasCmpProtocol(vb) || hasCmpProtocol(vc)) {
                    getReg(a) = Value(compareValues(vb, vc) == 0);
                    break;
                }
                getReg(a) = Value(Value::equals(vb, vc));
                break;
            }
            case OpCode::NEQ: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                else if (vb.isFloat() && vc.isFloat()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                else if (vb.isString() && vc.isString()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x04;
                else const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;

                if (vb.as_bits == vc.as_bits) {
                    getReg(a) = Value(vb.isFloat() && std::isnan(vb.asFloatRaw()));
                    break;
                }
                if (vb.isFloat() && vc.isFloat()) { getReg(a) = Value(vb.asFloatRaw() != vc.asFloatRaw()); break; }
                if (vb.isInt32() && vc.isInt32()) { getReg(a) = Value(true); break; }
                auto scheduleNeq = [&](const Value& self, ObjClosure* meth, ObjClass* owner,
                                      const Value& other, ProtocolContinuation continuation) {
                    int depth = -1;
                    frame->ip = ip;
                    if (!scheduleProtocolDunder(self, meth, owner, {other}, a, continuation, depth)) return false;
                    frame = &frames[depth];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    return true;
                };
                if (vb.isInstance()) {
                    auto [meth, owner] = findDunder(vb, DUNDER_NEQ);
                    if (meth) {
                        if (scheduleNeq(vb, meth, owner, vc, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vb, meth, owner, {vc})));
                        break;
                    }
                    auto [eqMeth, eqOwner] = findDunder(vb, DUNDER_EQ);
                    if (eqMeth) {
                        if (scheduleNeq(vb, eqMeth, eqOwner, vc, ProtocolContinuation::NegatedTruthiness)) break;
                        getReg(a) = Value(!evaluateTruthiness(callDunder(vb, eqMeth, eqOwner, {vc})));
                        break;
                    }
                }
                if (vc.isInstance()) {
                    auto [meth, owner] = findDunder(vc, DUNDER_NEQ);
                    if (meth) {
                        if (scheduleNeq(vc, meth, owner, vb, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vc, meth, owner, {vb})));
                        break;
                    }
                    auto [eqMeth, eqOwner] = findDunder(vc, DUNDER_EQ);
                    if (eqMeth) {
                        if (scheduleNeq(vc, eqMeth, eqOwner, vb, ProtocolContinuation::NegatedTruthiness)) break;
                        getReg(a) = Value(!evaluateTruthiness(callDunder(vc, eqMeth, eqOwner, {vb})));
                        break;
                    }
                }
                if (scheduleComparePredicate(vb, vc, a, 1)) break;
                if (hasCmpProtocol(vb) || hasCmpProtocol(vc)) {
                    getReg(a) = Value(compareValues(vb, vc) != 0);
                    break;
                }
                getReg(a) = Value(!Value::equals(vb, vc));
                break;
            }
            case OpCode::LT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value(vb.asInt32() < vc.asInt32()); break;
                } else if (vb.isFloat() && vc.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                    getReg(a) = Value(vb.asFloatRaw() < vc.asFloatRaw()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { auto [meth, owner] = findDunder(vb, DUNDER_LT); if (meth) { if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::Truthiness)) break; getReg(a) = Value(evaluateTruthiness(callDunder(vb, meth, owner, {vc}))); break; } }
                if (vc.isInstance()) { auto [meth, owner] = findDunder(vc, DUNDER_GT); if (meth) { if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::Truthiness)) break; getReg(a) = Value(evaluateTruthiness(callDunder(vc, meth, owner, {vb}))); break; } }
                if (scheduleComparePredicate(vb, vc, a, 2)) break;
                if (hasCmpProtocol(vb) || hasCmpProtocol(vc)) {
                    getReg(a) = Value(compareValues(vb, vc) < 0);
                    break;
                }
                getReg(a) = Value(vb < vc);
                break;
            }
            case OpCode::LE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value(vb.asInt32() <= vc.asInt32()); break;
                } else if (vb.isFloat() && vc.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                    getReg(a) = Value(vb.asFloatRaw() <= vc.asFloatRaw()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { 
                    auto [meth, owner] = findDunder(vb, DUNDER_LE);
                    if (meth) { 
                        if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vb, meth, owner, {vc}))); 
                        break; 
                    }
                    if (suppressOrderLtOp == op_ip) {
                        suppressOrderLtOp = -1;
                    } else {
                        auto [methLt, ownerLt] = findDunder(vb, DUNDER_LT);
                        if (methLt) {
                            if (scheduleOrderFallback(vb, methLt, ownerLt, vc, a, op_ip)) break;
                            if (evaluateTruthiness(callDunder(vb, methLt, ownerLt, {vc}))) {
                                getReg(a) = Value(true);
                                break;
                            }
                        }
                    }
                    auto [methEq, ownerEq] = findDunder(vb, DUNDER_EQ);
                    if (methEq) {
                        if (scheduleDunderFrame(vb, methEq, ownerEq, {vc}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vb, methEq, ownerEq, {vc})));
                        break;
                    }
                }
                if (vc.isInstance()) { 
                    auto [meth, owner] = findDunder(vc, DUNDER_GE);
                    if (meth) { 
                        if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vc, meth, owner, {vb}))); 
                        break; 
                    }
                    if (suppressOrderLtOp == op_ip) {
                        suppressOrderLtOp = -1;
                    } else {
                        auto [methGt, ownerGt] = findDunder(vc, DUNDER_GT);
                        if (methGt) {
                            if (scheduleOrderFallback(vc, methGt, ownerGt, vb, a, op_ip)) break;
                            if (evaluateTruthiness(callDunder(vc, methGt, ownerGt, {vb}))) {
                                getReg(a) = Value(true);
                                break;
                            }
                        }
                    }
                    auto [methEq, ownerEq] = findDunder(vc, DUNDER_EQ);
                    if (methEq) {
                        if (scheduleDunderFrame(vc, methEq, ownerEq, {vb}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vc, methEq, ownerEq, {vb})));
                        break;
                    }
                }
                if (scheduleComparePredicate(vb, vc, a, 3)) break;
                if (hasCmpProtocol(vb) || hasCmpProtocol(vc)) {
                    getReg(a) = Value(compareValues(vb, vc) <= 0);
                    break;
                }
                getReg(a) = Value(vb <= vc);
                break;
            }
            case OpCode::GT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value(vb.asInt32() > vc.asInt32()); break;
                } else if (vb.isFloat() && vc.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                    getReg(a) = Value(vb.asFloatRaw() > vc.asFloatRaw()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { 
                    auto [meth, owner] = findDunder(vb, DUNDER_GT);
                    if (meth) { 
                        if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vb, meth, owner, {vc}))); 
                        break; 
                    }
                    auto [methLt, ownerLt] = findDunder(vb, DUNDER_LT);
                    if (methLt) {
                        if (evaluateTruthiness(callDunder(vb, methLt, ownerLt, {vc}))) {
                            getReg(a) = Value(false);
                            break;
                        }
                        auto [methEq, ownerEq] = findDunder(vb, DUNDER_EQ);
                        if (methEq) {
                            getReg(a) = Value(!evaluateTruthiness(callDunder(vb, methEq, ownerEq, {vc})));
                            break;
                        }
                    }
                }
                if (vc.isInstance()) { 
                    auto [meth, owner] = findDunder(vc, DUNDER_LT);
                    if (meth) { 
                        if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vc, meth, owner, {vb}))); 
                        break; 
                    }
                    auto [methGt, ownerGt] = findDunder(vc, DUNDER_GT);
                    if (methGt) {
                        if (evaluateTruthiness(callDunder(vc, methGt, ownerGt, {vb}))) {
                            getReg(a) = Value(false);
                            break;
                        }
                        auto [methEq, ownerEq] = findDunder(vc, DUNDER_EQ);
                        if (methEq) {
                            getReg(a) = Value(!evaluateTruthiness(callDunder(vc, methEq, ownerEq, {vb})));
                            break;
                        }
                    }
                }
                if (scheduleComparePredicate(vb, vc, a, 4)) break;
                if (hasCmpProtocol(vb) || hasCmpProtocol(vc)) {
                    getReg(a) = Value(compareValues(vb, vc) > 0);
                    break;
                }
                getReg(a) = Value(vb > vc);
                break;
            }
            case OpCode::GE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    getReg(a) = Value(vb.asInt32() >= vc.asInt32()); break;
                } else if (vb.isFloat() && vc.isFloat()) {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                    getReg(a) = Value(vb.asFloatRaw() >= vc.asFloatRaw()); break;
                }
                const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) { 
                    auto [meth, owner] = findDunder(vb, DUNDER_GE);
                    if (meth) { 
                        if (scheduleDunderFrame(vb, meth, owner, {vc}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vb, meth, owner, {vc}))); 
                        break; 
                    }
                    auto [methLt, ownerLt] = findDunder(vb, DUNDER_LT);
                    if (methLt) {
                        if (scheduleDunderFrame(vb, methLt, ownerLt, {vc}, a, ProtocolContinuation::NegatedTruthiness)) break;
                        getReg(a) = Value(!evaluateTruthiness(callDunder(vb, methLt, ownerLt, {vc})));
                        break;
                    }
                }
                if (vc.isInstance()) { 
                    auto [meth, owner] = findDunder(vc, DUNDER_LE);
                    if (meth) { 
                        if (scheduleDunderFrame(vc, meth, owner, {vb}, a, ProtocolContinuation::Truthiness)) break;
                        getReg(a) = Value(evaluateTruthiness(callDunder(vc, meth, owner, {vb}))); 
                        break; 
                    }
                    auto [methGt, ownerGt] = findDunder(vc, DUNDER_GT);
                    if (methGt) {
                        if (scheduleDunderFrame(vc, methGt, ownerGt, {vb}, a, ProtocolContinuation::NegatedTruthiness)) break;
                        getReg(a) = Value(!evaluateTruthiness(callDunder(vc, methGt, ownerGt, {vb})));
                        break;
                    }
                }
                if (scheduleComparePredicate(vb, vc, a, 5)) break;
                if (hasCmpProtocol(vb) || hasCmpProtocol(vc)) {
                    getReg(a) = Value(compareValues(vb, vc) >= 0);
                    break;
                }
                getReg(a) = Value(vb >= vc);
                break;
            }
            case OpCode::CMP: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                else const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                if (vb.isInstance()) {
                    auto [m, owner] = findDunder(vb, DUNDER_CMP);
                    if (m && m->isBytecode()) {
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(vb, m, owner, {vc}, a,
                                                   ProtocolContinuation::CompareSign,
                                                   depth, -1, -1, 1)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                    }
                }
                if (vc.isInstance()) {
                    auto [m, owner] = findDunder(vc, DUNDER_RCMP);
                    if (m && m->isBytecode()) {
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(vc, m, owner, {vb}, a,
                                                   ProtocolContinuation::CompareSign,
                                                   depth, -1, -1, 1)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                    }
                    auto [m2, o2] = findDunder(vc, DUNDER_CMP);
                    if (m2 && m2->isBytecode()) {
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(vc, m2, o2, {vb}, a,
                                                   ProtocolContinuation::CompareSign,
                                                   depth, -1, -1, -1)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                    }
                }
                getReg(a) = Value(compareValues(vb, vc));
                break;
            }
            case OpCode::IS: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value vb = GET_RK(b); Value vc = GET_RK(c);
                if (vb.isInt32() && vc.isInt32()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                else if (vb.isFloat() && vc.isFloat()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                else if (vb.isString() && vc.isString()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x04;
                else const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                getReg(a) = Value(vb.as_bits == vc.as_bits);
                break;
            }
            case OpCode::JMP: {
                if (sax < 0) {
                    if (--interruptPollCountdown <= 0) {
                        interruptPollCountdown = 1024;
                        jc::checkInterrupt();
                    }
                    int loopHeaderIp = ip + sax;
                    if (loopHeaderIp >= 0 && loopHeaderIp < static_cast<int>(chunk->code.size())) {
                        ENSURE_OSR_LOOP_HEADERS();
                        if (chunk->osrLoopHeaderFlags[loopHeaderIp]) {
                            if (++const_cast<Chunk*>(chunk)->osrCounters[op_ip] >= 1000 && !scriptCanSuspend) {
                                jc::checkInterrupt();
                                if (g_enableJit && frame->closure && frame->closure->isBytecode()) {
                                    int fnIdx = frame->closure->compiledFnIndex;
                                    if (osrEntryPoints[fnIdx].find(loopHeaderIp) == osrEntryPoints[fnIdx].end()) {
                                        compileForOSR(fnIdx, loopHeaderIp);
                                    }
                                    bool osrTriggered = false;
                                    ATTEMPT_OSR(loopHeaderIp);
                                    if (osrTriggered) break;
                                }
                            }
                        }
                    }
                }
                ip += sax;
                break;
            }
            case OpCode::JMP_TRUE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value& val = getReg(a);
                bool cond;
                if (val.isBool()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x08; cond = val.asBool(); }
                else if (val.isInt32()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; cond = val.asInt32() != 0; }
                else if (val.isFloat()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; cond = val.asFloatRaw() != 0.0 && !std::isnan(val.asFloatRaw()); }
                else {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                    auto [boolMethod, boolOwner] = findDunder(val, DUNDER_BOOL);
                    if (boolMethod && boolMethod->isBytecode()) {
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(val, boolMethod, boolOwner, {}, a,
                                                   ProtocolContinuation::BoolRetry, depth,
                                                   op_ip, a)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                    }
                    cond = val.isInstance() ? evaluateTruthiness(val) : val.truthy();
                }
                if (cond) {
                    if (sbx < 0) {
                        if (--interruptPollCountdown <= 0) {
                            interruptPollCountdown = 1024;
                            jc::checkInterrupt();
                        }
                        int loopHeaderIp = ip + sbx;
                        if (loopHeaderIp >= 0 && loopHeaderIp < static_cast<int>(chunk->code.size())) {
                            ENSURE_OSR_LOOP_HEADERS();
                            if (chunk->osrLoopHeaderFlags[loopHeaderIp]) {
                                if (++const_cast<Chunk*>(chunk)->osrCounters[op_ip] >= 1000 && !scriptCanSuspend) {
                                    jc::checkInterrupt();
                                    if (g_enableJit && frame->closure && frame->closure->isBytecode()) {
                                        int fnIdx = frame->closure->compiledFnIndex;
                                        if (osrEntryPoints[fnIdx].find(loopHeaderIp) == osrEntryPoints[fnIdx].end()) {
                                            compileForOSR(fnIdx, loopHeaderIp);
                                        }
                                        bool osrTriggered = false;
                                        ATTEMPT_OSR(loopHeaderIp);
                                        if (osrTriggered) break;
                                    }
                                }
                            }
                        }
                    }
                    ip += sbx;
                }
                break;
            }
            case OpCode::JMP_FALSE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value& val = getReg(a);
                bool cond;
                if (val.isBool()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x08; cond = val.asBool(); }
                else if (val.isInt32()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01; cond = val.asInt32() != 0; }
                else if (val.isFloat()) { const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02; cond = val.asFloatRaw() != 0.0 && !std::isnan(val.asFloatRaw()); }
                else {
                    const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                    auto [boolMethod, boolOwner] = findDunder(val, DUNDER_BOOL);
                    if (boolMethod && boolMethod->isBytecode()) {
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(val, boolMethod, boolOwner, {}, a,
                                                   ProtocolContinuation::BoolRetry, depth,
                                                   op_ip, a)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                    }
                    cond = val.isInstance() ? evaluateTruthiness(val) : val.truthy();
                }
                if (!cond) {
                    if (sbx < 0) {
                        if (--interruptPollCountdown <= 0) {
                            interruptPollCountdown = 1024;
                            jc::checkInterrupt();
                        }
                        int loopHeaderIp = ip + sbx;
                        if (loopHeaderIp >= 0 && loopHeaderIp < static_cast<int>(chunk->code.size())) {
                            ENSURE_OSR_LOOP_HEADERS();
                            if (chunk->osrLoopHeaderFlags[loopHeaderIp]) {
                                if (++const_cast<Chunk*>(chunk)->osrCounters[op_ip] >= 1000 && !scriptCanSuspend) {
                                    jc::checkInterrupt();
                                    if (g_enableJit && frame->closure && frame->closure->isBytecode()) {
                                        int fnIdx = frame->closure->compiledFnIndex;
                                        if (osrEntryPoints[fnIdx].find(loopHeaderIp) == osrEntryPoints[fnIdx].end()) {
                                            compileForOSR(fnIdx, loopHeaderIp);
                                        }
                                        bool osrTriggered = false;
                                        ATTEMPT_OSR(loopHeaderIp);
                                        if (osrTriggered) break;
                                    }
                                }
                            }
                        }
                    }
                    ip += sbx;
                }
                break;
            }
            case OpCode::BUILD_LIST: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                for (int i = 0; i < c; ++i) {
                    Value v = getReg(b + i);
                    if (!v.isSpread()) continue;
                    auto* sp = static_cast<ObjSpread*>(v.asObj());
                    if (sp->isKeyword || !sp->value.isInstance()) continue;
                    auto [unpackMethod, unpackOwner] = findDunder(sp->value, "__unpack__");
                    if (!unpackMethod || !unpackMethod->isBytecode()) continue;
                    int depth = -1;
                    frame->ip = ip;
                    if (scheduleProtocolDunder(sp->value, unpackMethod, unpackOwner, {}, -1,
                                               ProtocolContinuation::UnpackSpread,
                                               depth, op_ip, -1, 1, 0, sp)) {
                        frame = &frames[depth];
                        chunk = frame->chunk;
                        code = chunk->code.data();
                        frameRegs = &registers[frame->registerBase];
                        ip = frame->ip;
                        goto build_list_suspended;
                    }
                }
                {
                    ObjList* list = GcHeap::get().allocate<ObjList>();
                    getReg(a) = Value(list); // ★ 立即 Root 防止 GC 误杀
                    for (int i = 0; i < c; ++i) {
                        Value v = getReg(b + i);
                        if (v.isSpread()) {
                            auto* sp = static_cast<ObjSpread*>(v.asObj());
                            if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in list literal.");
                            helpers::spreadPositional(sp->value, list->vec);
                        } else {
                            list->vec.push_back(v);
                        }
                    }
                }
                break;
            build_list_suspended:
                break;
            }
            case OpCode::BUILD_DICT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                ObjDict* dict = GcHeap::get().allocate<ObjDict>();
                getReg(a) = Value(dict); // ★ 立即 Root 防止 GC 误杀
                std::vector<Value> insKeys;
                std::vector<Value> insVals;
                for (int i = 0; i < c; ++i) {
                    Value k = getReg(b + i * 2);
                    Value v = getReg(b + i * 2 + 1);
                    if (k.isSpread()) {
                        // ★ rest entry：v 是 dict 或带 __mapping__ 的实例
                        auto* sp = static_cast<ObjSpread*>(k.asObj());
                        if (!sp->isKeyword) JC2_THROW(TypeError, "positional spread not allowed in dict literal.");
                        Value kwDictVal = v;
                        std::unique_ptr<GcValueGuard> upGuard;
                        if (!kwDictVal.isObjType(ObjType::DICT)) {
                            if (!kwDictVal.isInstance()) JC2_THROW(TypeError, "dict spread expects a dict or an instance with __mapping__().");
                            auto [upMethod, upOwner] = findDunder(kwDictVal, "__mapping__");
                            if (!upMethod) JC2_THROW(TypeError, "dict spread expects a dict or an instance with __mapping__().");
                            if (suppressMappingOp == op_ip) {
                                suppressMappingOp = -1;
                            } else {
                                if (upMethod->isBytecode()) {
                                    int depth = -1;
                                    int dst = b + i * 2 + 1;
                                    frame->ip = ip;
                                    if (scheduleProtocolDunder(kwDictVal, upMethod, upOwner, {}, dst,
                                                               ProtocolContinuation::MappingRetry,
                                                               depth, op_ip, dst)) {
                                        frame = &frames[depth];
                                        chunk = frame->chunk;
                                        code = chunk->code.data();
                                        frameRegs = &registers[frame->registerBase];
                                        ip = frame->ip;
                                        break;
                                    }
                                }
                                kwDictVal = callDunder(kwDictVal, upMethod, upOwner, {});
                                if (!kwDictVal.isObjType(ObjType::DICT)) JC2_THROW(TypeError, "__mapping__() must return a dict for dict spread.");
                                upGuard = std::make_unique<GcValueGuard>(kwDictVal);
                            }
                        }
                        for (const auto& [kk, vv] : static_cast<ObjDict*>(kwDictVal.asObj())->entries()) {
                            insKeys.push_back(kk); insVals.push_back(vv);
                        }
                    } else {
                        insKeys.push_back(k); insVals.push_back(v);
                    }
                }
                {
                    auto insertOp = makeContainerInsertOperation(false, Value(dict), insKeys, insVals);
                    if (insertOp) {
                        insertOp->resumeIp = ip;
                        insertOp->sinkRegister = -1;
                        frame->operation = std::move(insertOp);
                        break;
                    }
                    for (size_t ii = 0; ii < insKeys.size(); ++ii) dict->set(insKeys[ii], insVals[ii]);
                }
                break;
            }
            case OpCode::BUILD_SET: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                for (int i = 0; i < c; ++i) {
                    Value v = getReg(b + i);
                    if (!v.isSpread()) continue;
                    auto* sp = static_cast<ObjSpread*>(v.asObj());
                    if (sp->isKeyword || !sp->value.isInstance()) continue;
                    auto [unpackMethod, unpackOwner] = findDunder(sp->value, "__unpack__");
                    if (!unpackMethod || !unpackMethod->isBytecode()) continue;
                    int depth = -1;
                    frame->ip = ip;
                    if (scheduleProtocolDunder(sp->value, unpackMethod, unpackOwner, {}, -1,
                                               ProtocolContinuation::UnpackSpread,
                                               depth, op_ip, -1, 1, 0, sp)) {
                        frame = &frames[depth];
                        chunk = frame->chunk;
                        code = chunk->code.data();
                        frameRegs = &registers[frame->registerBase];
                        ip = frame->ip;
                        goto build_set_suspended;
                    }
                }
                {
                    ObjSet* set = GcHeap::get().allocate<ObjSet>();
                    getReg(a) = Value(set); // ★ 立即 Root 防止 GC 误杀
                    std::vector<Value> keys;
                    for (int i = 0; i < c; ++i) {
                        Value v = getReg(b + i);
                        if (v.isSpread()) {
                            auto* sp = static_cast<ObjSpread*>(v.asObj());
                            if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in set literal.");
                            std::vector<Value> tmp;
                            helpers::spreadPositional(sp->value, tmp);
                            for (auto& e : tmp) keys.push_back(e);
                        } else {
                            keys.push_back(v);
                        }
                    }
                    auto insertOp = makeContainerInsertOperation(true, Value(set), keys, {});
                    if (insertOp) {
                        insertOp->resumeIp = ip;
                        insertOp->sinkRegister = -1;
                        frame->operation = std::move(insertOp);
                        break;
                    }
                    for (auto& e : keys) set->add(e);
                }
                break;
            build_set_suspended:
                break;
            }
            case OpCode::BUILD_MATRIX: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                const auto& shape = chunk->matrixShapes.data()[c];
                uint16_t rows = shape.rows;
                const std::vector<uint16_t>& rowCols = shape.rowCols;

                int total = 0;
                for (uint16_t cols : rowCols) total += cols;

                std::vector<Value> cells;
                cells.reserve(static_cast<size_t>(total));
                for (int ii = 0; ii < total; ++ii) cells.push_back(getReg(b + ii));
                getReg(a) = buildMatrixValue(cells, rows, rowCols);
                break;
            }
            case OpCode::LIST_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                getReg(a) = Value(GcHeap::get().allocate<ObjList>());
                break;
            }
            case OpCode::LIST_APPEND: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value& listVal = getReg(a);
                if (listVal.isObjType(ObjType::LIST)) {
                    Value v = getReg(b);
                    if (v.isSpread()) {
                        auto* sp = static_cast<ObjSpread*>(v.asObj());
                        if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in list literal.");
                        if (sp->value.isInstance()) {
                            auto [unpackMethod, unpackOwner] = findDunder(sp->value, "__unpack__");
                            if (unpackMethod && unpackMethod->isBytecode()) {
                                int depth = -1;
                                frame->ip = ip;
                                if (scheduleProtocolDunder(sp->value, unpackMethod, unpackOwner, {},
                                                           -1, ProtocolContinuation::UnpackSpread,
                                                           depth, op_ip, -1, 1, 0, sp)) {
                                    frame = &frames[depth];
                                    chunk = frame->chunk;
                                    code = chunk->code.data();
                                    frameRegs = &registers[frame->registerBase];
                                    ip = frame->ip;
                                    break;
                                }
                            }
                        }
                        helpers::spreadPositional(sp->value, static_cast<ObjList*>(listVal.asObj())->mut());
                    } else {
                        static_cast<ObjList*>(listVal.asObj())->mut().push_back(v);
                    }
                } else {
                    JC2_THROW(RuntimeError, "LIST_APPEND target is not a list.");
                }
                break;
            }
            case OpCode::SET_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                getReg(a) = Value(GcHeap::get().allocate<ObjSet>());
                break;
            }
            case OpCode::SET_APPEND: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value& setVal = getReg(a);
                if (setVal.isObjType(ObjType::SET)) {
                    Value v = getReg(b);
                    if (v.isSpread()) {
                        auto* sp = static_cast<ObjSpread*>(v.asObj());
                        if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in set literal.");
                        if (sp->value.isInstance()) {
                            auto [unpackMethod, unpackOwner] = findDunder(sp->value, "__unpack__");
                            if (unpackMethod && unpackMethod->isBytecode()) {
                                int depth = -1;
                                frame->ip = ip;
                                if (scheduleProtocolDunder(sp->value, unpackMethod, unpackOwner, {},
                                                           -1, ProtocolContinuation::UnpackSpread,
                                                           depth, op_ip, -1, 1, 0, sp)) {
                                    frame = &frames[depth];
                                    chunk = frame->chunk;
                                    code = chunk->code.data();
                                    frameRegs = &registers[frame->registerBase];
                                    ip = frame->ip;
                                    break;
                                }
                            }
                        }
                        std::vector<Value> spreadValues;
                        helpers::spreadPositional(sp->value, spreadValues);
                        for (const auto& item : spreadValues) static_cast<ObjSet*>(setVal.asObj())->add(item);
                    } else {
                        auto* targetSet = static_cast<ObjSet*>(setVal.asObj());
                        if (lookupNeedsContinuation(LookupContainer::Set, setVal, v)) {
                            frame->ip = ip;
                            startKeyLookupFrame(frame, LookupContainer::Set, setVal, v, Value::none(),
                                                LookupMode::Insert, false, -1, ip);
                            break;
                        }
                        targetSet->add(v);
                    }
                } else {
                    JC2_THROW(RuntimeError, "SET_APPEND target is not a set.");
                }
                break;
            }
            case OpCode::DICT_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                getReg(a) = Value(GcHeap::get().allocate<ObjDict>());
                break;
            }
            case OpCode::DICT_APPEND: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                Value& dictVal = getReg(a);
                if (dictVal.isObjType(ObjType::DICT)) {
                    static_cast<ObjDict*>(dictVal.asObj())->set(getReg(b), getReg(c));
                } else {
                    JC2_THROW(RuntimeError, "DICT_APPEND target is not a dict.");
                }
                break;
            }
            case OpCode::STRINGIFY: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value v = getReg(b);
                if (v.isString()) {
                    getReg(a) = v;
                } else {
                    auto [d, owner] = findDunder(v, DUNDER_STR);
                    if (d) {
                        if (scheduleDunderFrame(v, d, owner, {}, a, ProtocolContinuation::None)) break;
                        getReg(a) = callDunder(v, d, owner, {});
                    } else {
                        std::ostringstream oss;
                        if (v.isUninit()) oss << "Uninitialized";
                        else oss << v;
                        getReg(a) = Value(oss.str());
                    }
                }
                break;
            }
            case OpCode::CONCAT_STRINGS: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                bool allStrings = true;
                size_t totalLen = 0;
                for (int i = 0; i < c; ++i) {
                    Value& v = getReg(b + i);
                    if (v.isString()) {
                        totalLen += v.asString().size();
                    } else {
                        allStrings = false;
                        break;
                    }
                }
                
                std::string result;
                if (allStrings) {
                    result.reserve(totalLen);
                    for (int i = 0; i < c; ++i) {
                        result += getReg(b + i).asString();
                    }
                } else {
                    for (int i = 0; i < c; ++i) {
                        Value& v = getReg(b + i);
                        if (v.isString()) {
                            result += v.asString();
                        } else {
                            std::ostringstream oss;
                            if (v.isUninit()) oss << "Uninitialized";
                            else oss << v;
                            result += oss.str();
                        }
                    }
                }
                getReg(a) = Value(result);
                break;
            }
            case OpCode::SET_KW_ARGC: {
                pendingKwArgc = ax;
                break;
            }
            case OpCode::FORMAT_STRING: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                const std::string& spec = chunk->constants.data()[c].asString();
                Value val = getReg(b);
                getReg(a) = Value(applyFormatSpec(val, spec));
                break;
            }
            case OpCode::INDEX_GET: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                bool noThrow = (c & 0x80) != 0;
                int dims = c & 0x7F;
                
                Value obj = getReg(b);
                std::vector<Value> args;
                args.reserve(dims);
                for (int i = 0; i < dims; ++i) {
                    args.push_back(getReg(b + 1 + i));
                }

                Value result;

                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    auto [getitemMethod, owner] = findDunder(obj, DUNDER_GETITEM);
                    if (getitemMethod) {
                        int depth = -1;
                        frame->ip = ip;
                        ProtocolContinuation continuation = noThrow
                            ? ProtocolContinuation::GetItemNoThrow
                            : ProtocolContinuation::None;
                        if (scheduleProtocolDunder(obj, getitemMethod, owner, args, a,
                                                   continuation, depth, -1, a)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                        try {
                            result = callDunder(obj, getitemMethod, owner, args);
                        } catch (...) {
                            if (noThrow) result = Value::uninit();
                            else throw;
                        }
                        getReg(a) = result;
                        break;
                    }
                    if (dims == 1 && args[0].isString()) {
                        std::string keyStr = args[0].asString();
                        if (isReservedInternalName(keyStr)) {
                            if (noThrow) result = Value::uninit();
                            else errAccessPrivateDynamic();
                            getReg(a) = result;
                            break;
                        }
                        ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                        bool foundPrivate = false;
                        if (ctxOwner) {
                            Value* pv = nullptr; PropFlags pdesc;
                            if (inst->ownStoragePrivate(ctxOwner, keyStr, pv, pdesc)) {
                                result = *pv;
                                foundPrivate = true;
                            }
                        }
                        if (!foundPrivate) {
                            const PropFlags pdesc = inst->propFlags(keyStr);
                            if (inst->ownHas(keyStr) && !inst->propFlags(keyStr).is_local) {result = *inst->ownGet(keyStr);}
 else {
                                if (noThrow) result = Value::uninit();
                                else JC2_THROW(RuntimeError, "Property '" + keyStr + "' not found.");
                            }
                        }
                        getReg(a) = result;
                        break;
                    } else {
                        if (noThrow) { getReg(a) = Value::uninit(); break; }
                        JC2_THROW(TypeError, "Instance does not support this indexing. Implement __getitem__.");
                    }
                }

                if (dims == 1) {
                    Value idx = args[0];
                    if (obj.isObjType(ObjType::LIST)) {
                        auto list = static_cast<ObjList*>(obj.asObj());
                        auto range = idx.parseIndex(static_cast<int>(list->vec.size()), noThrow);
                        if (!range.isSlice && range.scalarIdx == -1) result = Value::uninit();
                        else if (!range.isSlice) result = list->vec[range.scalarIdx];
                        else {
                            ObjList* resList = GcHeap::get().allocate<ObjList>();
                            resList->vec.reserve(range.sliceInfo.count);
                            for (int i = 0; i < range.sliceInfo.count; ++i) {
                                resList->vec.push_back(list->vec[range.sliceInfo.start + i * range.sliceInfo.step]);
                            }
                            result = Value(resList);
                        }
                    } else if (obj.isString()) {
                        ObjString* objStr = obj.asObjString();
                        auto range = idx.parseIndex(static_cast<int>(objStr->charLength), noThrow);
                        if (!range.isSlice && range.scalarIdx == -1) result = Value::uninit();
                        else if (!range.isSlice) {
                            if (objStr->isAscii) {
                                char c_str[2] = { objStr->str[range.scalarIdx], '\0' };
                                result = Value(c_str);
                            } else {
                                result = Value(utf8::substring(objStr->str, range.scalarIdx, 1, objStr->isAscii));
                            }
                        } else {
                            std::string resStr;
                            if (objStr->isAscii) {
                                resStr.reserve(range.sliceInfo.count);
                                for (int i = 0; i < range.sliceInfo.count; ++i) {
                                    resStr += objStr->str[range.sliceInfo.start + i * range.sliceInfo.step];
                                }
                            } else {
                                for (int i = 0; i < range.sliceInfo.count; ++i) {
                                    resStr += utf8::substring(objStr->str, range.sliceInfo.start + i * range.sliceInfo.step, 1, false);
                                }
                            }
                            result = Value(resStr);
                        }
                    } else if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
                        auto processMatGet = [&](const auto& m) -> Value {
                            using MatType = std::decay_t<decltype(m)>;
                            int n = m.getCols();
                            auto range = idx.parseIndex(n, noThrow);
                            if (!range.isSlice && range.scalarIdx == -1) return Value::uninit();
                            
                            if (!range.isSlice) {
                                // 列优先：A[i] 返回第 i 列（M×1）
                                using ElemType = std::decay_t<decltype(m(0,0))>;
                                std::vector<ElemType> col(m.getRows());
                                for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, range.scalarIdx);
                                return Value(MatType(m.getRows(), 1, col));
                            } else {
                                // 切片：列切片（M×count）
                                return Value(m.view(0, 1, m.getRows(), range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count));
                            }
                        };
                        try {
                            if (obj.isObjType(ObjType::REAL_MATRIX)) result = processMatGet(static_cast<ObjRealMatrix*>(obj.asObj())->mat);
                            else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) result = processMatGet(static_cast<ObjComplexMatrix*>(obj.asObj())->mat);
                            else result = processMatGet(static_cast<ObjSymMatrix*>(obj.asObj())->mat);
                        } catch (...) {
                            throw;
                        }
                    } else if (obj.isObjType(ObjType::DICT)) {
                        if (idx.isSlice()) JC2_THROW(TypeError, "Dict does not support slice indexing.");
                        auto dict = static_cast<ObjDict*>(obj.asObj());
                        if (lookupNeedsContinuation(LookupContainer::Dict, obj, idx)) {
                            frame->ip = ip;
                            startKeyLookupFrame(frame, LookupContainer::Dict, obj, idx, Value::none(),
                                                LookupMode::Find, noThrow, a, ip);
                            break;
                        }
                        auto it = dict->keyMap.find(idx);
                        if (it == dict->keyMap.end()) {
                            if (noThrow) result = Value::uninit();
                            else JC2_THROW(RuntimeError, "Key '" + idx.toRepr() + "' not found.");
                        } else {
                            result = dict->values[it->second];
                        }
                    } else if (obj.isObjType(ObjType::NAMESPACE)) {
                        auto ns = static_cast<ObjNamespace*>(obj.asObj());
                        if (!idx.isString()) {
                            if (noThrow) result = Value::uninit();
                            else JC2_THROW(RuntimeError, "Namespace keys must be strings.");
                        } else {
                            std::string key = idx.asString();
                            auto it = ns->fields.find(key);
                            if (it == ns->fields.end()) {
                                if (noThrow) result = Value::uninit();
                                else JC2_THROW(RuntimeError, "Key '" + key + "' not found in namespace.");
                            } else {
                                result = *(it->second.upval->location);
                            }
                        }
                    } else if (obj.isClass()) {
                        auto cls = static_cast<ObjClass*>(obj.asObj());
                        if (!idx.isString()) {
                            if (noThrow) result = Value::uninit();
                            else JC2_THROW(RuntimeError, "Class static field keys must be strings.");
                        } else {
                            std::string key = idx.asString();
                            if (isReservedInternalName(key)) {
                                if (noThrow) result = Value::uninit();
                                else errAccessPrivateDynamic();
                            } else {
                                bool foundStatic = false;
                                ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                                if (ctxOwner) {
                                    const PropertyDescriptor* pd = ctxOwner->ownPrivate(key);
                                    if (pd) {
                                        if (pd->val.isFunctionClosure()) {
                                            auto rawMethod = pd->val.asFunction();
                                            result = Value(rawMethod);
                                        } else {
                                            result = pd->val;
                                        }
                                        foundStatic = true;
                                    }
                                }
                                if (!foundStatic) {
                                    auto c_cls = cls;
                                    while (c_cls) {
                                        auto it = c_cls->properties.find(key);
                                        if (it != c_cls->properties.end() && !it->second.is_local) {
                                            if (it->second.val.isFunctionClosure()) {
                                                auto rawMethod = it->second.val.asFunction();
                                                result = Value(rawMethod);
                                            } else {
                                                result = it->second.val;
                                            }
                                            foundStatic = true;
                                            break;
                                        }
                                        c_cls = c_cls->parent;
                                    }
                                }
                                if (!foundStatic) {
                                    if (noThrow) result = Value::uninit();
                                    else JC2_THROW(RuntimeError, "Static field '" + key + "' not found in class.");
                                }
                            }
                        }
                    } else if (obj.isSlice()) {
                        if (!idx.isString()) {
                            if (noThrow) result = Value::uninit();
                            else JC2_THROW(RuntimeError, "Slice properties must be accessed with string keys.");
                        } else {
                            Value prop = obj.asSlice()->getProperty(idx.asString());
                            if (prop.isUninit()) {
                                if (noThrow) result = Value::uninit();
                                else JC2_THROW(RuntimeError, "Property '" + idx.asString() + "' not found on slice.");
                            } else {
                                result = prop;
                            }
                        }
                    } else {
                        if (noThrow) result = Value::uninit();
                        else JC2_THROW(RuntimeError, "Unsupported 1D index get.");
                    }
                } else if (dims == 2) {
                    Value rowIdx = args[0];
                    Value colIdx = args[1];
                    if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
                        auto processMatGet2D = [&](const auto& m) -> Value {
                            auto rRange = rowIdx.parseIndex(m.getRows(), noThrow);
                            auto cRange = colIdx.parseIndex(m.getCols(), noThrow);
                            
                            if ((!rRange.isSlice && rRange.scalarIdx == -1) || (!cRange.isSlice && cRange.scalarIdx == -1)) return Value::uninit();
                            
                            if (!rRange.isSlice && !cRange.isSlice) {
                                return Value(m(rRange.scalarIdx, cRange.scalarIdx));
                            } else if (!rRange.isSlice && cRange.isSlice) {
                                return Value(m.view(rRange.scalarIdx, 1, 1, cRange.sliceInfo.start, cRange.sliceInfo.step, cRange.sliceInfo.count));
                            } else if (rRange.isSlice && !cRange.isSlice) {
                                return Value(m.view(rRange.sliceInfo.start, rRange.sliceInfo.step, rRange.sliceInfo.count, cRange.scalarIdx, 1, 1));
                            } else {
                                return Value(m.view(rRange.sliceInfo.start, rRange.sliceInfo.step, rRange.sliceInfo.count, cRange.sliceInfo.start, cRange.sliceInfo.step, cRange.sliceInfo.count));
                            }
                        };
                        try {
                            if (obj.isObjType(ObjType::REAL_MATRIX)) result = processMatGet2D(static_cast<ObjRealMatrix*>(obj.asObj())->mat);
                            else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) result = processMatGet2D(static_cast<ObjComplexMatrix*>(obj.asObj())->mat);
                            else result = processMatGet2D(static_cast<ObjSymMatrix*>(obj.asObj())->mat);
                        } catch (...) {
                            throw;
                        }
                    } else {
                        if (noThrow) result = Value::uninit();
                        else JC2_THROW(RuntimeError, "Unsupported 2D index get.");
                    }
                } else {
                    JC2_THROW(RuntimeError, "Unsupported index dimensionality.");
                }
                getReg(a) = result;
                break;
            }
            case OpCode::INDEX_SET: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                int dims = c;
                Value obj = getReg(a);
                Value val = getReg(a + c + 1);
                
                std::vector<Value> args;
                args.reserve(dims);
                for (int i = 0; i < dims; ++i) {
                    args.push_back(getReg(a + 1 + i));
                }

                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    inst->checkModify();
                    auto [setitemMethod, owner] = findDunder(obj, DUNDER_SETITEM);
                    if (setitemMethod) {
                        args.push_back(val);
                        if (scheduleDunderFrame(obj, setitemMethod, owner, args, -1,
                                                ProtocolContinuation::None)) break;
                        callDunder(obj, setitemMethod, owner, args);
                        break;
                    }
                    if (dims == 1 && args[0].isString()) {
                        std::string keyStr = args[0].asString();
                        if (isReservedInternalName(keyStr)) {
                            errAccessPrivateDynamic();
                        }
                        ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                        bool foundPrivate = false;
                        if (ctxOwner) {
                            Value* pv = nullptr; PropFlags pdesc;
                            if (inst->ownStoragePrivate(ctxOwner, keyStr, pv, pdesc)) {
                                if (pdesc.is_const) JC2_THROW(RuntimeError, "Cannot modify const private property '" + keyStr + "'.");
                                invalidateJITOnContainerReplace(*pv, val);
                                *pv = val;
                                foundPrivate = true;
                            }
                        }
                        if (!foundPrivate) {
                            Value oldVal = Value::none();
                            const PropFlags pdesc = inst->propFlags(keyStr);
                            if (inst->ownHas(keyStr)) {oldVal = *inst->ownGet(keyStr);}

                            invalidateJITOnContainerReplace(oldVal, val);
                            inst->setProperty(keyStr, val);
                        }
                        break;
                    } else {
                        JC2_THROW(TypeError, "Instance does not support this indexing. Implement __setitem__.");
                    }
                }

                if (dims == 1) {
                    Value idx = args[0];
                    if (obj.isObjType(ObjType::LIST)) {
                        auto list = static_cast<ObjList*>(obj.asObj());
                        auto range = idx.parseIndex(static_cast<int>(list->vec.size()), false);
                        if (!range.isSlice) {
                            invalidateJITOnContainerReplace(list->vec[range.scalarIdx], val);
                            list->mut()[range.scalarIdx] = val;
                        } else {
                            if (val.isObjType(ObjType::LIST)) {
                                const auto& srcL = static_cast<ObjList*>(val.asObj())->vec;
                                if (static_cast<int>(srcL.size()) != range.sliceInfo.count) JC2_THROW(RuntimeError, "Slice assignment size mismatch.");
                                for (int k = 0; k < range.sliceInfo.count; ++k) list->mut()[range.sliceInfo.start + k * range.sliceInfo.step] = srcL[k];
                            } else {
                                for (int i = 0; i < range.sliceInfo.count; ++i) list->mut()[range.sliceInfo.start + i * range.sliceInfo.step] = val;
                            }
                        }
                    } else if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
                        errMatImmutableSetItem();
                    } else if (obj.isObjType(ObjType::DICT)) {
                        if (idx.isSlice()) JC2_THROW(TypeError, "Dict does not support slice indexing.");
                        auto dict = static_cast<ObjDict*>(obj.asObj());
                        if (lookupNeedsContinuation(LookupContainer::Dict, obj, idx)) {
                            frame->ip = ip;
                            startKeyLookupFrame(frame, LookupContainer::Dict, obj, idx, val,
                                                LookupMode::Insert, false, -1, ip);
                            break;
                        }
                        Value oldVal = Value::none();
                        auto dit = dict->keyMap.find(idx);
                        if (dit != dict->keyMap.end()) oldVal = dict->values[dit->second];
                        invalidateJITOnContainerReplace(oldVal, val);
                        dict->set(idx, val);
                    } else if (obj.isObjType(ObjType::NAMESPACE)) {
                        auto ns = static_cast<ObjNamespace*>(obj.asObj());
                        if (!idx.isString()) JC2_THROW(RuntimeError, "Namespace keys must be strings.");
                        std::string key = idx.asString();
                        Value oldVal = Value::none();
                        auto nsIt = ns->fields.find(key);
                        if (nsIt != ns->fields.end()) oldVal = *(nsIt->second.upval->location);
                        invalidateJITOnContainerReplace(oldVal, val);
                        ns->setField(key, val);
                    } else if (obj.isClass()) {
                        auto cls = static_cast<ObjClass*>(obj.asObj());
                        if (!idx.isString()) JC2_THROW(RuntimeError, "Class static field keys must be strings.");
                        std::string key = idx.asString();
                        if (isReservedInternalName(key)) {
                            errAccessPrivateDynamic();
                        }
                        
                        bool found = false;
                        ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                        if (ctxOwner) {
                            PropertyDescriptor* pd = ctxOwner->ownPrivateMut(key);
                            if (pd) {
                                if (pd->is_const) JC2_THROW(RuntimeError, "Cannot modify const private static property '" + key + "'.");
                                invalidateJITOnContainerReplace(pd->val, val);
                                pd->val = val;
                                found = true;
                            }
                        }
                        if (!found) {
                            auto c_cls = cls;
                            while (c_cls) {
                                auto it = c_cls->properties.find(key);
                                if (it != c_cls->properties.end() && it->second.is_field_decl) {
                                    // 字段声明不是类成员：类上的赋值照旧新建一个 static（§2.6）
                                    c_cls = c_cls->parent;
                                    continue;
                                }
                                if (it != c_cls->properties.end()) {
                                    // ★ 类定义完成后模板冻结（§2.8）：类上的赋值碰不到实例方法模板
                                    // 统一写规则（§2.6）：实例方法模板住另一张表，这里只会看到 static
                                    if (!it->second.is_static) JC2_THROW(RuntimeError, "Internal: class write resolved into the member table.");
                                    if (it->second.is_local) {
                                        if (c_cls == cls) JC2_THROW(RuntimeError, "Cannot modify private static property '" + key + "'.");
                                        break;
                                    }
                                    if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot modify const static property '" + key + "'.");
                                    invalidateJITOnContainerReplace(it->second.val, val);
                                    it->second.val = val;
                                    found = true;
                                    break;
                                }
                                c_cls = c_cls->parent;
                            }
                        }
                        if (!found) {
                            invalidateJITOnContainerReplace(Value::none(), val);
                            if (cls) cls->properties[key] = { val, false, false, false, true };
                        }
                    } else {
                        JC2_THROW(RuntimeError, "Unsupported 1D index set.");
                    }
                } else if (dims == 2) {
                    Value rowIdx = args[0];
                    Value colIdx = args[1];
                    if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
                        errMatImmutableSetElement();
                    } else {
                        JC2_THROW(RuntimeError, "Unsupported 2D index set.");
                    }
                } else {
                    JC2_THROW(RuntimeError, "Unsupported index dimensionality.");
                }
                break;
            }
            case OpCode::ITER_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                uint8_t destructFlag = static_cast<uint8_t>(c);
                Value iterable = getReg(b);

                if (iterable.isInstance()) {
                    auto [method, owner] = findDunder(iterable, DUNDER_ITER);
                    if (method) {
                        if (method->isBytecode()) {
                            int depth = -1;
                            frame->ip = ip;
                            if (scheduleProtocolDunder(iterable, method, owner, {}, -1,
                                                       ProtocolContinuation::IterInit, depth,
                                                       -1, a)) {
                                frame = &frames[depth];
                                chunk = frame->chunk;
                                code = chunk->code.data();
                                frameRegs = &registers[frame->registerBase];
                                ip = frame->ip;
                                break;
                            }
                        }
                        Value iterObj = callDunder(iterable, method, owner, {});
                        getReg(a) = makeIteratorState(iterObj);
                        break;
                    }
                }
                
                if (iterable.isTask()) {
                    getReg(a) = taskIteratorInit(static_cast<ObjTask*>(iterable.asObj()));
                    break;
                }

                if (iterable.isObjType(ObjType::LIST)) {
                    // Snapshot at loop entry: appending inside the loop must
                    // not extend the iteration.
                    ObjList* snapshot = GcHeap::get().allocate<ObjList>();
                    GcObjGuard snapshotGuard(snapshot);
                    snapshot->vec = static_cast<ObjList*>(iterable.asObj())->vec;
                    snapshot->is_frozen = true;
                    ObjList* state = GcHeap::get().allocate<ObjList>();
                    state->vec.push_back(Value(snapshot));
                    state->vec.push_back(Value::fromInt32(0));
                    getReg(a) = Value(state);
                    break;
                }

                if (iterable.isString() ||
                    iterable.isObjType(ObjType::REAL_MATRIX) || iterable.isObjType(ObjType::COMPLEX_MATRIX) ||
                    iterable.isObjType(ObjType::SYM_MATRIX)) {
                    ObjList* state = GcHeap::get().allocate<ObjList>();
                    state->vec.push_back(iterable);
                    state->vec.push_back(Value::fromInt32(0));
                    getReg(a) = Value(state);
                    break;
                }
                
                ObjList* elements = GcHeap::get().allocate<ObjList>();
                getReg(a) = Value(elements); // ★ 立即 Root 防止 GC 误杀
                
                if (iterable.isObjType(ObjType::DICT)) {
                    const auto* d = static_cast<ObjDict*>(iterable.asObj());
                    if (destructFlag) {
                        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& key = d->keyAt(_i); const Value& val = d->values[_i];
                            ObjList* pair = GcHeap::get().allocate<ObjList>();
                            pair->vec.push_back(key);
                            pair->vec.push_back(val);
                            pair->is_frozen = true;
                            elements->vec.push_back(Value(pair));
                        }
                    } else {
                        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& key = d->keyAt(_i);
                            elements->vec.push_back(key);
                        }
                    }
                } else if (iterable.isObjType(ObjType::NAMESPACE)) {
                    const auto* ns = static_cast<ObjNamespace*>(iterable.asObj());
                    if (destructFlag) {
                        for (const auto& [key, field] : ns->fields) {
                            ObjList* pair = GcHeap::get().allocate<ObjList>();
                            pair->vec.push_back(Value(key));
                            pair->vec.push_back(*(field.upval->location));
                            pair->is_frozen = true;
                            elements->vec.push_back(Value(pair));
                        }
                    } else {
                        for (const auto& [key, field] : ns->fields) {
                            elements->vec.push_back(Value(key));
                        }
                    }
                } else if (iterable.isClass()) {
                    const auto* cls = static_cast<ObjClass*>(iterable.asObj());
                    std::unordered_set<std::string> seen;
                    while (cls) {
                        if (destructFlag) {
                            for (const auto& [key, prop] : cls->properties) {
                                if (prop.is_local || seen.count(key)) continue;
                                if (isReservedInternalName(key)) continue;
                                seen.insert(key);
                                ObjList* pair = GcHeap::get().allocate<ObjList>();
                                pair->vec.push_back(Value(key));
                                pair->vec.push_back(prop.val);
                                pair->is_frozen = true;
                                elements->vec.push_back(Value(pair));
                            }
                        } else {
                            for (const auto& [key, prop] : cls->properties) {
                                if (prop.is_local || seen.count(key)) continue;
                                if (isReservedInternalName(key)) continue;
                                seen.insert(key);
                                elements->vec.push_back(Value(key));
                            }
                        }
                        cls = cls->parent;
                    }
                } else if (iterable.isObjType(ObjType::SET)) {
                    const auto* s = static_cast<ObjSet*>(iterable.asObj());
                    for (size_t _i = 0; _i < s->storageSize(); ++_i) { if (!s->isAlive(_i)) continue; const Value& val = s->keyAt(_i);
                        elements->vec.push_back(val);
                    }
                } else if (iterable.isInstance()) {
                    auto inst = iterable.asInstance();
                    if (destructFlag) {
                        inst->ownForEach([&](const std::string& key, const PropertyDescriptor& prop) {
                        if (prop.is_local) return;
                        if (isReservedInternalName(key)) return;
                        ObjList* pair = GcHeap::get().allocate<ObjList>();
                        pair->vec.push_back(Value(key));
                        pair->vec.push_back(prop.val);
                        pair->is_frozen = true;
                        elements->vec.push_back(Value(pair));
                    });
                    } else {
                        inst->ownForEach([&](const std::string& key, const PropertyDescriptor& prop) {
                        if (prop.is_local) return;
                        if (isReservedInternalName(key)) return;
                        elements->vec.push_back(Value(key));
                    });
                    }
                } else {
                    JC2_THROW(RuntimeError, "Cannot iterate over this type.");
                }
                
                ObjList* state = GcHeap::get().allocate<ObjList>();
                state->vec.push_back(Value(elements));
                state->vec.push_back(Value::fromInt32(0));
                getReg(a) = Value(state);
                break;
            }
            case OpCode::ITER_NEXT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                
                Value& stateVal = getReg(b);
                
                auto state = static_cast<ObjList*>(stateVal.asObj());
                if (!state->vec.empty() && state->vec[0].isTask()) {
                    getReg(a) = taskIteratorNext(static_cast<ObjTask*>(state->vec[0].asObj()));
                    break;
                }
                if (state->vec.size() >= 2 && state->vec[1].isInt32()) {
                    Value iterTarget = state->vec[0];
                    int i = state->vec[1].asInt32();
                
                    if (iterTarget.isObjType(ObjType::LIST)) {
                            const auto& elems = static_cast<ObjList*>(iterTarget.asObj())->vec;
                            if (i >= static_cast<int>(elems.size())) {
                                getReg(a) = Value::uninit();
                            } else {
                                getReg(a) = elems[i];
                                state->vec[1] = Value::fromInt32(i + 1);
                            }
                            break;
                        } else if (iterTarget.isString()) {
                            ObjString* objStr = iterTarget.asObjString();
                            if (i >= static_cast<int>(objStr->charLength)) {
                                getReg(a) = Value::uninit();
                            } else {
                                if (objStr->isAscii) {
                                    getReg(a) = Value(std::string(1, objStr->str[i]));
                                    state->vec[1] = Value::fromInt32(i + 1);
                                } else {
                                    int byteOffset = state->vec.size() > 2 ? state->vec[2].asInt32() : 0;
                                    int charLen = 1;
                                    unsigned char ch = objStr->str[byteOffset];
                                    if ((ch & 0xE0) == 0xC0) charLen = 2;
                                    else if ((ch & 0xF0) == 0xE0) charLen = 3;
                                    else if ((ch & 0xF8) == 0xF0) charLen = 4;
                                
                                    getReg(a) = Value(objStr->str.substr(byteOffset, charLen));
                                    state->vec[1] = Value::fromInt32(i + 1);
                                    if (state->vec.size() > 2) state->vec[2] = Value::fromInt32(byteOffset + charLen);
                                    else state->vec.push_back(Value::fromInt32(byteOffset + charLen));
                                }
                            }
                            break;
                        } else if (iterTarget.isObjType(ObjType::REAL_MATRIX)) {
                            const auto& m = static_cast<ObjRealMatrix*>(iterTarget.asObj())->mat;
                            int len = m.getCols();
                            if (i >= len) {
                                getReg(a) = Value::uninit();
                            } else {
                                std::vector<double> col(m.getRows());
                                for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, i);
                                getReg(a) = Value(RealMatrix(m.getRows(), 1, col));
                                state->vec[1] = Value::fromInt32(i + 1);
                            }
                            break;
                        } else if (iterTarget.isObjType(ObjType::COMPLEX_MATRIX)) {
                            const auto& m = static_cast<ObjComplexMatrix*>(iterTarget.asObj())->mat;
                            int len = m.getCols();
                            if (i >= len) {
                                getReg(a) = Value::uninit();
                            } else {
                                std::vector<Complex> col(m.getRows());
                                for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, i);
                                getReg(a) = Value(ComplexMatrix(m.getRows(), 1, col));
                                state->vec[1] = Value::fromInt32(i + 1);
                            }
                            break;
                        } else if (iterTarget.isObjType(ObjType::SYM_MATRIX)) {
                            const auto& m = static_cast<ObjSymMatrix*>(iterTarget.asObj())->mat;
                            int len = m.getCols();
                            if (i >= len) {
                                getReg(a) = Value::uninit();
                            } else {
                                std::vector<SymExpr> col(m.getRows());
                                for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, i);
                                getReg(a) = Value(SymMatrix(m.getRows(), 1, col));
                                state->vec[1] = Value::fromInt32(i + 1);
                            }
                            break;
                        }
                    }
                
                Value iterObj = state->vec[0];
                if (iterObj.isInstance() && iterObj.asInstance()->c_nativeNext) {
                    getReg(a) = iterObj.asInstance()->c_nativeNext(iterObj.asInstance());
                } else {
                    ObjClosure* method = state->vec[1].asFunction();
                    ObjClass* owner = state->vec.size() > 2 ? static_cast<ObjClass*>(state->vec[2].asObj()) : nullptr;
                    if (method->isBytecode()) {
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(iterObj, method, owner, {}, a,
                                                   ProtocolContinuation::Next, depth,
                                                   -1, a)) {
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            break;
                        }
                    }
                    // ★ `__next__` 抛 StopIteration = 迭代到头（§2.1.1）。只裹这一次调用，
                    //   循环体（拿到值之后的代码）不在 try 里，用户自己抛的 StopIteration 不会被吞。
                    bool exhausted = false;
                    Value nextVal;
                    try {
                        nextVal = callDunder(iterObj, method, owner, {});
                    } catch (const ValueException& ex) {
                        if (!isStopIteration(ex.val)) throw;
                        exhausted = true;
                    } catch (const Jc2Error& ex) {
                        if (!isStopIteration(ex)) throw;
                        exhausted = true;
                    }
                    if (exhausted) {
                        getReg(a) = Value::uninit();
                    } else {
                        getReg(a) = nextVal;
                    }
                }
                break;
            }
            case OpCode::IN: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                Value needle = getReg(b);
                Value haystack = getReg(c);
                if (haystack.isObjType(ObjType::DICT) || haystack.isObjType(ObjType::SET)) {
                    LookupContainer lc = haystack.isObjType(ObjType::DICT) ? LookupContainer::Dict : LookupContainer::Set;
                    if (lookupNeedsContinuation(lc, haystack, needle)) {
                        auto lookup = std::make_shared<KeyLookup>(this, lc, haystack, needle, Value::none(), LookupMode::Has, false);
                        auto lookupOp = std::make_shared<Continuation>();
                        lookupOp->resume = [lookup](Value in) { return lookup->resume(std::move(in)); };
                        lookupOp->mark = [lookup]() { lookup->mark(); };
                        lookupOp->sinkRegister = a;
                        lookupOp->resumeIp = ip;
                        frame->operation = std::move(lookupOp);
                        break;
                    }
                }
                if (haystack.isObjType(ObjType::LIST)) {
                    auto containsOp = makeListContainsOperation(haystack, needle);
                    if (containsOp) {
                        containsOp->sinkRegister = a;
                        containsOp->resumeIp = ip;
                        frame->operation = std::move(containsOp);
                        break;
                    }
                }

                bool found = false;
                
                if (needle.isString() && haystack.isString()) {
                    found = haystack.asString().find(needle.asString()) != std::string::npos;
                } else if (haystack.isObjType(ObjType::LIST)) {
                    const auto& L = static_cast<ObjList*>(haystack.asObj())->vec;
                    for (const auto& e : L) {
                        try {
                            bool eq = (needle.isString() && e.isString()) ? (needle.asString() == e.asString()) : Value::equals(needle, e);
                            if (eq) {
                                found = true;
                                break;
                            }
                        } catch (...) {}
                    }
                } else if (haystack.isObjType(ObjType::DICT)) {
                    auto d = static_cast<ObjDict*>(haystack.asObj());
                    found = d->keyMap.find(needle) != d->keyMap.end();
                } else if (haystack.isObjType(ObjType::NAMESPACE)) {
                    auto ns = static_cast<ObjNamespace*>(haystack.asObj());
                    if (needle.isString()) {
                        found = ns->fields.find(needle.asString()) != ns->fields.end();
                    }
                } else if (haystack.isClass()) {
                    auto cls = static_cast<ObjClass*>(haystack.asObj());
                    if (needle.isString()) {
                        std::string key = needle.asString();
                        ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                        if (ctxOwner) {
                            auto it = ctxOwner->properties.find(key);
                            if (it != ctxOwner->properties.end() && it->second.is_local) {
                                found = true;
                            }
                        }
                        if (!found) {
                            while (cls) {
                                const PropertyDescriptor* pit = cls->ownMember(key);
                                if (pit && !pit->is_local) {
                                    found = true;
                                    break;
                                }
                                cls = cls->parent;
                            }
                        }
                    } else if (needle.isInstance()) {
                        // ★ 类/ trait 作为"类型"用时，实例归属判定与 isinstance 同一套语义
                        //   （trait 组合、祖先链都要算），否则 `B() in A` 会和
                        //   `isinstance(B(), A)` 给出互相矛盾的答案。
                        //   注意本文件里解释器 OpCode::IN 与 VM::opIn（JIT callout）各有一份
                        //   实现，两处必须同步。
                        found = needle.asInstance()->classDef->conformsTo(cls);
                    }
                } else if (haystack.isObjType(ObjType::SET)) {
                    auto s = static_cast<ObjSet*>(haystack.asObj());
                    if (lookupNeedsContinuation(LookupContainer::Set, haystack, needle)) {
                        frame->ip = ip;
                        startKeyLookupFrame(frame, LookupContainer::Set, haystack, needle, Value::none(),
                                            LookupMode::Find, false, a, ip);
                        break;
                    }
                    found = s->keys.find(needle) != s->keys.end();
                } else if (haystack.isObjType(ObjType::REAL_MATRIX)) {
                    const auto& m = static_cast<ObjRealMatrix*>(haystack.asObj())->mat;
                    if (needle.isNumber() || needle.isObjType(ObjType::BIGINT) || needle.isObjType(ObjType::FRACTION)) {
                        double nv = needle.asFloat();
                        for (int i = 0; i < m.getRows(); ++i) {
                            for (int j = 0; j < m.getCols(); ++j) {
                                if (m(i, j) == nv) { found = true; break; }
                            }
                            if (found) break;
                        }
                    }
                } else if (haystack.isObjType(ObjType::COMPLEX_MATRIX)) {
                    const auto& m = static_cast<ObjComplexMatrix*>(haystack.asObj())->mat;
                    if (needle.isNumber() || needle.isObjType(ObjType::BIGINT) || needle.isObjType(ObjType::FRACTION) || needle.isObjType(ObjType::COMPLEX)) {
                        Complex nv = needle.asComplex();
                        for (int i = 0; i < m.getRows(); ++i) {
                            for (int j = 0; j < m.getCols(); ++j) {
                                if (m(i, j) == nv) { found = true; break; }
                            }
                            if (found) break;
                        }
                    }
                } else if (haystack.isObjType(ObjType::SYM_MATRIX)) {
                    const auto& m = static_cast<ObjSymMatrix*>(haystack.asObj())->mat;
                    if (needle.isSymbolic() || needle.isNumber() || needle.isBigInt() || needle.isObjType(ObjType::FRACTION) || needle.isComplex()) {
                        SymExpr nv = needle.asSymbolic();
                        for (int i = 0; i < m.getRows(); ++i) {
                            for (int j = 0; j < m.getCols(); ++j) {
                                if (m(i, j) == nv) { found = true; break; }
                            }
                            if (found) break;
                        }
                    }
                } else if (haystack.isType()) {
                    auto td = static_cast<ObjTypeDef*>(haystack.asObj());
                    found = checkValueType(needle, td);  // 包含：needle 是 td 类型的值
                } else if (haystack.isInstance()) {
                    auto [method, owner] = findDunder(haystack, DUNDER_CONTAINS);
                    if (method) {
                        if (scheduleDunderFrame(haystack, method, owner, {needle}, a,
                                                ProtocolContinuation::Truthiness)) break;
                        found = evaluateTruthiness(callDunder(haystack, method, owner, {needle}));
                    } else {
                        auto inst = haystack.asInstance();
                        if (needle.isString()) {
                            std::string key = needle.asString();
                            ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                            if (ctxOwner) {
                                if (inst->hasPrivate(ctxOwner, key)) found = true;
                            }
                            if (!found) {
                                if (inst->ownHas(key) && !inst->propFlags(key).is_local) found = true;

                            }
                            if (!found) {
                                auto cls = inst->classDef;
                                while (cls) {
                                    auto cit = cls->properties.find(key);
                                    if (cit != cls->properties.end() && !cit->second.is_local && !cit->second.is_static && cit->second.val.isFunctionClosure()) {
                                        found = true;
                                        break;
                                    }
                                    cls = cls->parent;
                                }
                                if (!found) {
                                    auto [getattrMethod, getattrOwner] = findDunder(haystack, DUNDER_GETATTR);
                                    if (getattrMethod) {
                                        if (getattrMethod->isBytecode()) {
                                            int depth = -1;
                                            frame->ip = ip;
                                            if (scheduleProtocolDunder(haystack, getattrMethod, getattrOwner, {needle}, a,
                                                                       ProtocolContinuation::HasAttrNoThrow, depth, -1, a)) {
                                                frame = &frames[depth];
                                                chunk = frame->chunk;
                                                code = chunk->code.data();
                                                frameRegs = &registers[frame->registerBase];
                                                ip = frame->ip;
                                                break;
                                            }
                                        }
                                        try {
                                            callDunder(haystack, getattrMethod, getattrOwner, {needle});
                                            found = true;
                                        } catch (...) {
                                            // Fall through to false
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else {
                    JC2_THROW(RuntimeError, "'in' requires a string, list, dict, set, matrix, or instance.");
                }
                
                getReg(a) = Value(found);
                break;
            }
            case OpCode::TRY_BEGIN: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                ExceptionHandler handler;
                handler.frameIndex = frameCount - 1;
                handler.ip = ip + sbx;
                handler.registerBase = frame->registerBase;
                handler.silent = (a & 0x80) != 0;
                handler.errReg = a & 0x7F;
                handler.deferBase = static_cast<int>(deferStack.size());
                handler.includeStackDepth = includeNamespaceStack.size();
                exceptionHandlers.push_back(handler);
                break;
            }
            case OpCode::TRY_END: {
                if (!exceptionHandlers.empty()) {
                    exceptionHandlers.pop_back();
                }
                break;
            }
            case OpCode::THROW: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (silentUnwindActive()) throw SilentUnwind{};
                Value errVal = getReg(a);
                frame->ip = ip;
                errVal = wrapException(nullptr, "Exception", errVal);
                throw ValueException(errVal);
            }
            case OpCode::THROW_TYPED: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                if (silentUnwindActive()) throw SilentUnwind{};
                Value errVal = getReg(a);
                Value clsVal = chunk->constants.data()[bx];
                ObjClass* errCls = clsVal.isClass() ? static_cast<ObjClass*>(clsVal.asObj()) : nullptr;
                frame->ip = ip;
                errVal = wrapException(errCls, nullptr, errVal);
                throw ValueException(errVal);
            }
            case OpCode::CLASS: case OpCode::TRAIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (bx == ESCAPE_NORMAL_16) bx = FETCH_EXTRA();
                const std::string& name = chunk->constants.data()[bx].asString();
                auto cls = GcHeap::get().allocate<ObjClass>();
                cls->name = name;
                cls->isTrait = (op == OpCode::TRAIT);
                getReg(a) = Value(cls);
                break;
            }
            case OpCode::METHOD:
            case OpCode::METHOD_PRIVATE:
            case OpCode::METHOD_CONST:
            case OpCode::METHOD_PRIVATE_CONST:
            case OpCode::METHOD_ABSTRACT:
            case OpCode::METHOD_ABSTRACT_PRIVATE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                const std::string& methodName = chunk->constants.data()[b].asString();
                Value classVal = getReg(a);
                Value closureVal = getReg(c);
                
                if (!classVal.isClass()) JC2_THROW(RuntimeError, "METHOD requires a class.");
                auto cls = static_cast<ObjClass*>(classVal.asObj());
                
                if (closureVal.isFunctionClosure()) {
                    ObjClosure* fn = closureVal.asFunction();
                    bool isAbstract = (op == OpCode::METHOD_ABSTRACT || op == OpCode::METHOD_ABSTRACT_PRIVATE);
                    // ★ 生命周期钩子不占类成员表的键位：init / finalize / 字段初始化器
                    //   是类的生命周期，不是可继承、可反射的属性。修饰符（local/const）
                    //   对它们没有意义，这里一律忽略，避免出现"写了 local init 就永远不执行"
                    //   的静默陷阱。
                    if (methodName == JC2_USER_INIT_NAME || methodName == "<finalize>" || methodName == JC2_FIELD_INIT_NAME) {
                        fn->owner_class = cls;
                        PropertyDescriptor pd{closureVal, false, false, isAbstract};
                        if (methodName == JC2_USER_INIT_NAME) cls->initFn = pd;
                        else if (methodName == "<finalize>") cls->finalizeFn = pd;
                        else cls->fieldInitFn = pd;
                        break;
                    }
                    // ★ 实例方法进 members（模板表），不进 properties（static 域）：
                    //   `C.名字 = 值` 只写 static 域，写不到模板（§2.6 统一写规则）。
                    auto& bag = cls->members;
                    if (op == OpCode::METHOD_PRIVATE || op == OpCode::METHOD_PRIVATE_CONST || op == OpCode::METHOD_ABSTRACT_PRIVATE) {
                        fn->is_local = true;
                        fn->owner_class = cls;
                        // ★ 私有方法进本类的私有表（纯名字）：既不进槽位编号表，也不进
                        //   ownMembers —— 后者用于 trait 覆盖判定，私有属性按词法各归其主、
                        //   本来就不参与覆盖。
                        if (cls) {
                            cls->privateMembers[methodName] = {closureVal, op == OpCode::METHOD_PRIVATE_CONST, true, isAbstract};
                        }
                    } else {
                        if (cls) {
                            // ★ 记录定义类：私有属性按词法解析时要用它判断"这段代码属于哪个类"。
                            //   公开方法历史上不写 owner_class，于是父类方法与子类方法无法区分。
                            fn->owner_class = cls;
                            // ★ 子类覆盖从 trait 继承来的默认方法时，签名必须一致
                            //   （私有方法按词法作用域各归其主，不走这里）
                            checkTraitDefaultOverride(cls, methodName, fn);
                            if (methodName.empty() || methodName[0] != '<') cls->internSlot(methodName);
                            bag[methodName] = {closureVal, op == OpCode::METHOD_CONST, false, isAbstract};
                            cls->ownMembers.insert(methodName);
                        }
                    }
                } else {
                    JC2_THROW(RuntimeError, "Invalid closure type for method.");
                }
                break;
            }
            case OpCode::INHERIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                
                Value subClass = getReg(a);
                Value superClass = getReg(b);
                
                if (!subClass.isClass() || !superClass.isClass()) JC2_THROW(RuntimeError, "Inheritance requires two classes.");
                auto sub = static_cast<ObjClass*>(subClass.asObj());
                auto sup = static_cast<ObjClass*>(superClass.asObj());
                if (sup->isTrait)
                    JC2_THROW(TypeError, "'" + sup->name + "' is a trait; compose it with 'with', not 'extends'.");
                
                if (sub) {
                    sub->parent = sup;
                    sub->inheritSlotsFrom(sup);   // ★ 父类编号在前
                }
                break;
            }
            case OpCode::WITH_TRAIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                
                Value classVal = getReg(a);
                Value traitVal = getReg(b);
                if (!classVal.isClass() || !traitVal.isClass()) JC2_THROW(RuntimeError, "WITH_TRAIT requires two classes.");
                auto cls = static_cast<ObjClass*>(classVal.asObj());
                auto tr = static_cast<ObjClass*>(traitVal.asObj());
                if (!tr->isTrait) JC2_THROW(TypeError, "'" + tr->name + "' is not a trait.");
                applyTrait(cls, tr, cls->ownMembers);
                cls->inheritSlotsFrom(tr);        // ★ trait 编号随后（自身成员仍然最后）
                break;
            }
            case OpCode::FREEZE_CLASS: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value classVal = getReg(a);
                if (!classVal.isClass()) JC2_THROW(RuntimeError, "FREEZE_CLASS requires a class.");
                auto cls = static_cast<ObjClass*>(classVal.asObj());
                cls->is_frozen = true;
                break;
            }
            case OpCode::GET_PRIVATE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[c]);
                Value keyVal = chunk->constants.data()[ic.nameIdx];
                Value obj = getReg(b);
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                    if (!owner) errAccessPrivateOutsideClass();
                    ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
                    
                    Value* pdv = nullptr; PropFlags pdf;
                    ObjClass* foundIn = nullptr;
                    if (VM::findPrivateMember(owner, inst, keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
                        if (pdv->isFunctionClosure()) {
                            auto rawMethod = pdv->asFunction();
                            getReg(a) = Value(rawMethod);
                        } else {
                            getReg(a) = *pdv;
                        }
                        break;
                    }
                    
                    JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' is not accessible on this receiver.");
                } else if (obj.isClass()) {
                    ObjClass* owner = frame->classContext.isClass()
                        ? static_cast<ObjClass*>(frame->classContext.asObj())
                        : static_cast<ObjClass*>(obj.asObj());
                    ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
                    
                    Value* pdv = nullptr; PropFlags pdf;
                    ObjClass* foundIn = nullptr;
                    if (VM::findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
                        if (pdv->isFunctionClosure()) {
                            auto rawMethod = pdv->asFunction();
                            getReg(a) = Value(rawMethod);
                        } else {
                            getReg(a) = *pdv;
                        }
                        break;
                    }
                    JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' is not accessible on this receiver.");
                }
                JC2_THROW(RuntimeError, "Cannot get private property on this type.");
            }
            case OpCode::GET_PROP: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[c]);
                Value keyVal = chunk->constants.data()[ic.nameIdx];
                Value obj = getReg(b);
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    const PropFlags pdesc = inst->propFlags(keyVal.asString());
                    if (inst->ownHas(keyVal.asString()) && !inst->propFlags(keyVal.asString()).is_local) {getReg(a) = *inst->ownGet(keyVal.asString());
                        break;}

                } else if (obj.isObjType(ObjType::DICT)) {
                    auto d = static_cast<ObjDict*>(obj.asObj());
                    if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
                        if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                            getReg(a) = d->values[ic.cachedFieldIndex];
                            break;
                        }
                    }
                    auto it = d->keyMap.find(keyVal);
                    if (it != d->keyMap.end()) {
                        getReg(a) = d->values[it->second];
                        ic.cachedBuiltinType = BuiltinType::DICT;
                        ic.cachedFieldIndex = static_cast<int>(it->second);
                        break;
                    }
                }

                const std::string& field = keyVal.asString();
                bool found = false;
                Value result;
                
                BuiltinType objBt = BuiltinType::UNKNOWN;
                if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
                else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
                else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
                else if (obj.isString()) objBt = BuiltinType::STRING;
                else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
                else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
                else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

                if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
                    auto rawMethod = ic.cachedMethod;
                    result = Value(rawMethod);
                    found = true;
                } else if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
                        auto rawMethod = ic.cachedMethod;
                        result = Value(rawMethod);
                        found = true;
                    }
                    if (!found) {
                        auto cls = inst->classDef;
                        while (cls) {
                            const PropertyDescriptor* it = cls->ownMember(field);
                            if (it && !it->is_local && !it->is_static && it->val.isFunctionClosure()) {
                                auto rawMethod = it->val.asFunction();
                                ic.cachedClassId = inst->classDef->classId;
                                ic.cachedMethod = rawMethod;
                                ic.cachedClass = cls;
                                result = Value(rawMethod);
                                found = true;
                                break;
                            }
                            cls = cls->parent;
                        }
                        if (!found) {
                            auto pit = instanceProto->properties.find(field);
                            if (pit != instanceProto->properties.end() && !pit->second.is_local) {
                                if (pit->second.val.isFunctionClosure()) {
                                    auto rawMethod = pit->second.val.asFunction();
                                    ic.cachedClassId = inst->classDef->classId;
                                    ic.cachedMethod = rawMethod;
                                    ic.cachedClass = instanceProto;
                                    result = Value(rawMethod);
                                } else {
                                    result = pit->second.val;
                                }
                                found = true;
                            }
                        }
                        if (!found) {
                            if (suppressGetattrOp == op_ip) {
                                suppressGetattrOp = -1;
                            } else {
                                auto [getattrMethod, owner] = findDunder(obj, "__getattr__");
                                if (getattrMethod) {
                                    if (getattrMethod->isBytecode()) {
                                        int depth = -1;
                                        frame->ip = ip;
                                        if (scheduleProtocolDunder(obj, getattrMethod, owner,
                                                                   {Value(field)}, a,
                                                                   ProtocolContinuation::GetAttr,
                                                                   depth, op_ip, -1)) {
                                            frame = &frames[depth];
                                            chunk = frame->chunk;
                                            code = chunk->code.data();
                                            frameRegs = &registers[frame->registerBase];
                                            ip = frame->ip;
                                            break;
                                        }
                                    }
                                    try {
                                        result = callDunder(obj, getattrMethod, owner, {Value(field)});
                                        found = true;
                                    } catch (...) {
                                        found = false;
                                    }
                                }
                            }
                        }
                    }
                } else if (!found) {
                    ObjClass* nativeProto = nullptr;
                    if (objBt == BuiltinType::LIST) nativeProto = listProto;
                    else if (objBt == BuiltinType::DICT) nativeProto = dictProto;
                    else if (objBt == BuiltinType::SET) nativeProto = setProto;
                    else if (objBt == BuiltinType::STRING) nativeProto = stringProto;
                    else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = matrixProto;
                                        if (!nativeProto && obj.isTask()) nativeProto = taskProto;
        if (!nativeProto && obj.isTask()) nativeProto = taskProto;

                    if (nativeProto) {
                        auto it = nativeProto->properties.find(field);
                        if (it != nativeProto->properties.end() && !it->second.is_local) {
                            if (it->second.val.isFunctionClosure()) {
                                auto rawMethod = it->second.val.asFunction();
                                ic.cachedBuiltinType = objBt;
                                ic.cachedMethod = rawMethod;
                                ic.cachedClass = nativeProto;
                                result = Value(rawMethod);
                            } else {
                                result = it->second.val;
                            }
                            found = true;
                        }
                    }
                }
                
                bool strictNamespaceMissing = false;
                if (!found && obj.isObjType(ObjType::NAMESPACE)) {
                    auto ns = static_cast<ObjNamespace*>(obj.asObj());
                    auto it = ns->fields.find(field);
                    if (it != ns->fields.end()) {
                        result = *(it->second.upval->location);
                        found = true;
                    } else {
                        auto pit = namespaceProto->properties.find(field);
                        if (pit != namespaceProto->properties.end() && !pit->second.is_local) {
                            result = pit->second.val;
                            found = true;
                        } else {
                            strictNamespaceMissing = ns->is_package;
                        }
                    }
                } else if (!found && obj.isSlice()) {
                    Value prop = obj.asSlice()->getProperty(field);
                    if (!prop.isUninit()) {
                        result = prop;
                        found = true;
                    }
                } else if (!found && obj.isClass()) {
                    auto cls = static_cast<ObjClass*>(obj.asObj());
                    while (cls) {
                        auto it = cls->properties.find(field);
                        if (it != cls->properties.end() && !it->second.is_local && it->second.is_static) {
                            if (it->second.val.isFunctionClosure()) {
                                auto rawMethod = it->second.val.asFunction();
                                result = Value(rawMethod);
                            } else {
                                result = it->second.val;
                            }
                            found = true;
                            break;
                        }
                        cls = cls->parent;
                    }
                    if (!found && classProto) {
                        auto pit = classProto->properties.find(field);
                        if (pit != classProto->properties.end() && !pit->second.is_local) {
                            result = pit->second.val;
                            found = true;
                        }
                    }
                }
                
                if (!found) {
                    if (strictNamespaceMissing) {
                        JC2_THROW(RuntimeError, "Property '" + field + "' not found.");
                    }
                    if (ic.cachedGlobalSlot == -4) {
                        

                        result = getBuiltinClosure(field);
                        found = true;
                    } else {
                        if (ic.cachedGlobalSlot >= 0) {
                            if (globals[ic.cachedGlobalSlot].isFunctionClosure()) {
                            

                                result = Value(globals[ic.cachedGlobalSlot].asFunction());
                                found = true;
                            }
                        } else {
                            auto gIt = globalNames.find(field);
                            if (gIt != globalNames.end() && globals[gIt->second].isFunctionClosure()) {
                                ic.cachedGlobalSlot = gIt->second;
                            

                                result = Value(globals[gIt->second].asFunction());
                                found = true;
                            }
                        }

                        if (!found) {
                            auto nIt = nativeBuiltins.find(field);
                            if (nIt != nativeBuiltins.end()) {
                                

                                NativeCallable nativeFn = nIt->second;
                                
                                auto ait = builtinArity.find(field);
                                std::set<int> allowedArities;
                                if (ait != builtinArity.end()) allowedArities = ait->second;

                                ic.cachedGlobalSlot = -4;
                                ic.cachedNativeFn = std::make_any<NativeCallable>(nativeFn);
                                
                                result = getBuiltinClosure(field);
                                found = true;
                            }
                        }
                    }
                }

                if (!found) {
                    JC2_THROW(RuntimeError, "Property '" + field + "' not found.");
                }
                getReg(a) = result;
                break;
            }
            case OpCode::TRY_GET_PROP: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[c]);
                Value keyVal = chunk->constants.data()[ic.nameIdx];
                Value obj = getReg(b);
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    const PropFlags pdesc = inst->propFlags(keyVal.asString());
                    if (inst->ownHas(keyVal.asString()) && !inst->propFlags(keyVal.asString()).is_local) {getReg(a) = *inst->ownGet(keyVal.asString());
                        break;}

                } else if (obj.isObjType(ObjType::DICT)) {
                    auto d = static_cast<ObjDict*>(obj.asObj());
                    if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
                        if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                            getReg(a) = d->values[ic.cachedFieldIndex];
                            break;
                        }
                    }
                    auto it = d->keyMap.find(keyVal);
                    if (it != d->keyMap.end()) {
                        getReg(a) = d->values[it->second];
                        ic.cachedBuiltinType = BuiltinType::DICT;
                        ic.cachedFieldIndex = static_cast<int>(it->second);
                        break;
                    }
                }

                const std::string& field = keyVal.asString();
                bool found = false;
                Value result;
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
                        auto rawMethod = ic.cachedMethod;
                        result = Value(rawMethod);
                        found = true;
                    }
                    if (!found) {
                        auto cls = inst->classDef;
                        while (cls) {
                            const PropertyDescriptor* it = cls->ownMember(field);
                            if (it && !it->is_local && !it->is_static && it->val.isFunctionClosure()) {
                                auto rawMethod = it->val.asFunction();
                                ic.cachedClassId = inst->classDef->classId;
                                ic.cachedMethod = rawMethod;
                                ic.cachedClass = cls;
                                result = Value(rawMethod);
                                found = true;
                                break;
                            }
                            cls = cls->parent;
                        }
                        if (!found) {
                            auto pit = instanceProto->properties.find(field);
                            if (pit != instanceProto->properties.end() && !pit->second.is_local) {
                                if (pit->second.val.isFunctionClosure()) {
                                    auto rawMethod = pit->second.val.asFunction();
                                    ic.cachedClassId = inst->classDef->classId;
                                    ic.cachedMethod = rawMethod;
                                    ic.cachedClass = instanceProto;
                                    result = Value(rawMethod);
                                } else {
                                    result = pit->second.val;
                                }
                                found = true;
                            }
                        }
                        if (!found) {
                            if (suppressGetattrOp == op_ip) {
                                suppressGetattrOp = -1;
                            } else {
                                auto [getattrMethod, owner] = findDunder(obj, "__getattr__");
                                if (getattrMethod) {
                                    if (getattrMethod->isBytecode()) {
                                        int depth = -1;
                                        frame->ip = ip;
                                        if (scheduleProtocolDunder(obj, getattrMethod, owner,
                                                                   {Value(field)}, a,
                                                                   ProtocolContinuation::GetAttr,
                                                                   depth, op_ip, -1)) {
                                            frame = &frames[depth];
                                            chunk = frame->chunk;
                                            code = chunk->code.data();
                                            frameRegs = &registers[frame->registerBase];
                                            ip = frame->ip;
                                            break;
                                        }
                                    }
                                    try {
                                        result = callDunder(obj, getattrMethod, owner, {Value(field)});
                                        found = true;
                                    } catch (...) {
                                        found = false;
                                    }
                                }
                            }
                        }
                    }
                } else {
                    ObjClass* nativeProto = nullptr;
                    if (obj.isObjType(ObjType::LIST)) nativeProto = listProto;
                    else if (obj.isObjType(ObjType::DICT)) nativeProto = dictProto;
                    else if (obj.isObjType(ObjType::SET)) nativeProto = setProto;
                    else if (obj.isString()) nativeProto = stringProto;
                    else if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX)) nativeProto = matrixProto;
                                        else if (obj.isTask()) nativeProto = taskProto;

                    if (nativeProto) {
                        auto it = nativeProto->properties.find(field);
                        if (it != nativeProto->properties.end() && !it->second.is_local) {
                            if (it->second.val.isFunctionClosure()) {
                                auto rawMethod = it->second.val.asFunction();
                                result = Value(rawMethod);
                            } else {
                                result = it->second.val;
                            }
                            found = true;
                        }
                    }
                }
                
                if (!found && obj.isObjType(ObjType::NAMESPACE)) {
                    auto ns = static_cast<ObjNamespace*>(obj.asObj());
                    auto it = ns->fields.find(field);
                    if (it != ns->fields.end()) {
                        result = *(it->second.upval->location);
                        found = true;
                    }
                } else if (!found && obj.isSlice()) {
                    Value prop = obj.asSlice()->getProperty(field);
                    if (!prop.isUninit()) {
                        result = prop;
                        found = true;
                    }
                } else if (!found && obj.isClass()) {
                    auto cls = static_cast<ObjClass*>(obj.asObj());
                    auto it = cls->properties.find(field);
                    if (it != cls->properties.end() && !it->second.is_local && !it->second.is_field_decl && it->second.is_static) {
                        result = it->second.val;
                        found = true;
                    }
                }
                
                if (!found) {
                    if (ic.cachedGlobalSlot == -4) {
                        result = getBuiltinClosure(field);
                        found = true;
                    } else {
                        if (ic.cachedGlobalSlot >= 0) {
                            if (globals[ic.cachedGlobalSlot].isFunctionClosure()) {
                            
                                result = Value(globals[ic.cachedGlobalSlot].asFunction());
                                found = true;
                            }
                        } else {
                            auto gIt = globalNames.find(field);
                            if (gIt != globalNames.end() && globals[gIt->second].isFunctionClosure()) {
                                ic.cachedGlobalSlot = gIt->second;
                            
                                result = Value(globals[gIt->second].asFunction());
                                found = true;
                            }
                        }

                        if (!found) {
                            auto nIt = nativeBuiltins.find(field);
                            if (nIt != nativeBuiltins.end()) {
                                

                                
                                ic.cachedGlobalSlot = -4;
                                ic.cachedNativeFn = std::make_any<NativeCallable>(nIt->second);
                                
                                result = getBuiltinClosure(field);
                                found = true;
                            }
                        }
                    }
                }

                if (found) {
                    getReg(a) = Value(true);
                    getReg(a + 1) = result;
                } else {
                    getReg(a) = Value(false);
                    getReg(a + 1) = Value::none();
                }
                break;
            }
            case OpCode::SET_PRIVATE:
            case OpCode::DEFINE_PRIVATE:
            case OpCode::DEFINE_PRIVATE_CONST: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[b]);
                Value keyVal = chunk->constants.data()[ic.nameIdx];
                Value obj = getReg(a);
                Value val = getReg(c);
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    inst->checkModify();
                    ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                    if (!owner) errAccessPrivateOutsideClass();
                    ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
                    
                    const std::string& pname = keyVal.asString();
                    if (op == OpCode::SET_PRIVATE) {
                        Value* pdv = nullptr; PropFlags pdf;
                        ObjClass* foundIn = nullptr;
                        if (!VM::findPrivateMember(owner, inst, pname, pdv, pdf, lexical, &foundIn, true)) {
                            JC2_THROW(RuntimeError, "Private property '" + pname + "' is not accessible on this receiver.");
                        }
                        if (pdf.is_const) JC2_THROW(RuntimeError, "Cannot modify const private property '" + pname + "'.");
                        // ★ 省略初值的私有字段：类表里那份只是「声明登记」（is_field_decl），
                        //   实例上还没有对应存储。就地改写会写到类上、跨实例共享，故改为先在
                        //   实例上建立该字段再写入（带初值的字段由 <fieldinit> 建好，走不到这里）。
                        bool classFieldDecl = false;
                        if (foundIn && !inst->hasPrivate(foundIn, pname)) {
                            const PropertyDescriptor* ce = foundIn->ownPrivate(pname);
                            classFieldDecl = (ce && ce->is_field_decl);
                        }
                        if (classFieldDecl) {
                            inst->putPrivate(foundIn, pname, val, false);
                        } else {
                            // 其余情形（实例属性 / 私有 static / trait 表）保持就地改写
                            *pdv = val;
                        }
                    } else {
                        if (inst->hasPrivate(owner, pname)) JC2_THROW(RuntimeError, "Private property '" + pname + "' already defined.");
                        inst->putPrivate(owner, pname, val, op == OpCode::DEFINE_PRIVATE_CONST);
                    }
                } else if (obj.isClass()) {
                    auto cls = static_cast<ObjClass*>(obj.asObj());
                    if (cls->is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen trait '" + cls->name + "'.");
                    std::string keyStr = keyVal.asString();
                    if (op == OpCode::SET_PRIVATE) {
                        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                        if (!owner) errAccessPrivateOutsideClass();
                        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
                        Value* pdv = nullptr; PropFlags pdf;
                        ObjClass* foundIn = nullptr;
                        if (!VM::findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), keyStr, pdv, pdf, lexical, &foundIn)) {
                            JC2_THROW(RuntimeError, "Private static property '" + keyStr + "' is not accessible on this receiver.");
                        }
                        if (pdf.is_const) JC2_THROW(RuntimeError, "Cannot modify const private static property '" + keyStr + "'.");
                        *pdv = val;
                    } else {
                        if (val.isUninit()) {
                            // Instance private field declaration registration.
                            cls->privateMembers[keyStr] = { Value::none(), op == OpCode::DEFINE_PRIVATE_CONST, true, false, false, true };
                            break;
                        }
                        auto it = cls->properties.find(keyStr);
                        if (it != cls->properties.end() && !it->second.is_field_decl && it->second.is_local) JC2_THROW(RuntimeError, "Private static property '" + keyStr + "' already defined.");
                        cls->properties[keyStr] = { val, op == OpCode::DEFINE_PRIVATE_CONST, true, false, true, false };
                    }
                } else {
                    JC2_THROW(RuntimeError, "Cannot set private property on this type.");
                }
                break;
            }
            case OpCode::DEFINE_PROP:
            case OpCode::DEFINE_PROP_CONST: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[b]);
                Value keyVal = chunk->constants.data()[ic.nameIdx];
                Value obj = getReg(a);
                Value val = getReg(c);
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    inst->checkModify();
                    std::string keyStr = keyVal.asString();
                    
                    if (inst->ownHas(keyStr)) {if (inst->propFlags(keyStr).is_local) JC2_THROW(RuntimeError, "Cannot access private property '" + keyStr + "' externally.");
                        // ★ 字段默认值初始化可能来自多个初始化器（本类 + 各 trait + 父类），
                        // 按「派生优先」顺序执行时后写者即为最终值，因此这里**不是**重复定义错误。
                        // 只有真·重复声明才报错，而那种情况由编译期的重定义检查拦截。
                        *inst->ownGetMut(keyStr) = val;
                        if (op == OpCode::DEFINE_PROP_CONST) inst->ownFlagSet(keyStr, true, false);
                        break;}

                    
                    // ★ 类链上的 const 成员不许被实例影子覆盖（docs/OOP_MODEL_DESIGN.md §2.6）：
                    //   const 只管它所在的那个域——类域那份在类上写会被拒，实例域这份在这里被拒。
                    for (auto* cc = inst->classDef; cc; cc = cc->parent) {
                        auto cit = cc->properties.find(keyStr);
                        // 字段声明登记不算类成员：实例上的那份正是这个字段自己的值
                        if (cit != cc->properties.end() && !cit->second.is_local && !cit->second.is_field_decl && cit->second.is_const)
                            JC2_THROW(RuntimeError, "Cannot modify const property '" + keyStr + "'.");
                    }
                    inst->ownPut(keyStr, val, op == OpCode::DEFINE_PROP_CONST, false);
                } else if (obj.isClass()) {
                    auto cls = static_cast<ObjClass*>(obj.asObj());
                    if (cls->is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen trait '" + cls->name + "'.");
                    std::string keyStr = keyVal.asString();
                    if (val.isNone()) {
                        // ★ 字段声明登记（值为 none）：只带标志，不带值；对类/实例都不可见，
                        //   也不参与 const 检查，因此 K.cf = 21 仍会新建一个 static。
                        if (cls) {
                            cls->properties[keyStr] = { Value::none(), op == OpCode::DEFINE_PROP_CONST, false, false, false, true };
                            cls->internSlot(keyStr);
                        }
                        break;
                    }
                    auto it = cls->properties.find(keyStr);
                    if (it != cls->properties.end() && !it->second.is_field_decl) {
                        JC2_THROW(RuntimeError, "Static property '" + keyStr + "' already defined.");
                    }
                    // ★ 静态属性覆盖从 trait 继承来的默认方法时同样校验签名。
                    //   （实例方法走 OpCode::METHOD，那条路径上有同一份检查。）
                    if (cls) checkTraitDefaultOverride(cls, keyStr, val.isFunctionClosure() ? val.asFunction() : nullptr);
                    if (cls && val.isFunctionClosure() && !val.asFunction()->owner_class) val.asFunction()->owner_class = cls;
                    if (cls) {
                        cls->properties[keyStr] = { val, op == OpCode::DEFINE_PROP_CONST, false, false, true };
                        cls->ownMembers.insert(keyStr);
                    }
                } else {
                    JC2_THROW(RuntimeError, "Cannot define property on this type.");
                }
                break;
            }
            case OpCode::SET_PROP: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[b]);
                Value keyVal = chunk->constants.data()[ic.nameIdx];
                Value obj = getReg(a);
                Value val = getReg(c);
                
                if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    std::string keyStr = keyVal.asString();
                    
                    auto [setattrMethod, owner] = findDunder(obj, DUNDER_SETATTR);
                    if (setattrMethod) {
                        inst->checkModify();
                        const PropFlags pdesc = inst->propFlags(keyStr);
                        if (inst->ownHas(keyStr)) {if (pdesc.is_local) errModifyPrivateProp(keyStr);
                            if (pdesc.is_const) errModifyConstProp(keyStr);}

                        if (scheduleDunderFrame(obj, setattrMethod, owner, {keyVal, val}, -1,
                                                ProtocolContinuation::None)) break;
                        callDunder(obj, setattrMethod, owner, {keyVal, val});
                    } else {
                        // ★ 容器属性被替换时，失效所有 JIT 代码（INSTANCE 分支）
                        Value oldVal = Value::none();
                        const PropFlags pdesc = inst->propFlags(keyStr);
                        if (inst->ownHas(keyStr)) {oldVal = *inst->ownGet(keyStr);}

                        invalidateJITOnContainerReplace(oldVal, val);
                        inst->setProperty(keyStr, val);
                    }
                } else if (obj.isObjType(ObjType::DICT)) {
                    auto d = static_cast<ObjDict*>(obj.asObj());
                    if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
                        if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                            invalidateJITOnContainerReplace(d->values[ic.cachedFieldIndex], val);
                            d->values[ic.cachedFieldIndex] = val;
                            goto set_prop_dict_done;
                        }
                    }
                    {
                        auto it = d->keyMap.find(keyVal);
                        if (it != d->keyMap.end()) {
                            invalidateJITOnContainerReplace(d->values[it->second], val);
                            d->values[it->second] = val;
                            ic.cachedBuiltinType = BuiltinType::DICT;
                            ic.cachedFieldIndex = static_cast<int>(it->second);
                        } else {
                            invalidateJITOnContainerReplace(Value::none(), val);
                            ic.cachedBuiltinType = BuiltinType::DICT;
                            ic.cachedFieldIndex = static_cast<int>(d->storageSize());
                            d->set(keyVal, val);
                        }
                    }
                set_prop_dict_done:;
                } else if (obj.isObjType(ObjType::NAMESPACE)) {
                    auto ns = static_cast<ObjNamespace*>(obj.asObj());
                    Value oldVal = Value::none();
                    auto nsIt = ns->fields.find(keyVal.asString());
                    if (nsIt != ns->fields.end()) oldVal = *(nsIt->second.upval->location);
                    invalidateJITOnContainerReplace(oldVal, val);
                    ns->setField(keyVal.asString(), val);
                } else if (obj.isClass()) {
                    auto cls = static_cast<ObjClass*>(obj.asObj());
                    if (cls->is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen trait '" + cls->name + "'.");
                    std::string keyStr = keyVal.asString();
                    
                    bool found = false;
                    auto c_cls = cls;
                    while (c_cls) {
                        auto it = c_cls->properties.find(keyStr);
                        if (it != c_cls->properties.end() && it->second.is_field_decl) {
                            // 字段声明不是类成员：类上的赋值照旧新建一个 static（§2.6）
                            c_cls = c_cls->parent;
                            continue;
                        }
                        if (it != c_cls->properties.end()) {
                            // ★ 类定义完成后模板冻结（§2.8）：类上的赋值碰不到实例方法模板
                            if (!it->second.is_static) JC2_THROW(RuntimeError, "Cannot modify frozen method template '" + keyStr + "'.");
                            if (it->second.is_local) {
                                if (c_cls == cls) JC2_THROW(RuntimeError, "Cannot modify private static property '" + keyStr + "'.");
                                break;
                            }
                            if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot modify const static property '" + keyStr + "'.");
                            invalidateJITOnContainerReplace(it->second.val, val);
                            it->second.val = val;
                            found = true;
                            break;
                        }
                        c_cls = c_cls->parent;
                    }
                    if (!found) {
                        invalidateJITOnContainerReplace(Value::none(), val);
                        if (cls && val.isFunctionClosure() && !val.asFunction()->owner_class) val.asFunction()->owner_class = cls;
                        if (cls) cls->properties[keyStr] = { val, false, false, false, true };
                    }
                } else {
                    JC2_THROW(RuntimeError, "Cannot set property on this type.");
                }
                break;
            }
            case OpCode::DICT_REST: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                Value obj = getReg(b);
                Value excludeKeysVal = getReg(c);
                std::unordered_set<std::string> excludeKeys;
                if (excludeKeysVal.isObjType(ObjType::LIST)) {
                    for (const auto& k : static_cast<ObjList*>(excludeKeysVal.asObj())->vec) {
                        if (k.isString()) excludeKeys.insert(k.asString());
                    }
                }
                
                ObjDict* restDict = GcHeap::get().allocate<ObjDict>();
                getReg(a) = Value(restDict); // ★ 立即 Root 防止 GC 误杀
                if (obj.isObjType(ObjType::DICT)) {
                    auto d = static_cast<ObjDict*>(obj.asObj());
                    for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
                        if (k.isString() && excludeKeys.count(k.asString())) continue;
                        restDict->set(k, v);
                    }
                } else if (obj.isInstance()) {
                    auto inst = obj.asInstance();
                    inst->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
                    if (prop.is_local) return;
                    if (isReservedInternalName(k)) return;
                    if (excludeKeys.count(k)) return;
                    restDict->set(Value(k), prop.val);
                });
                } else if (obj.isObjType(ObjType::NAMESPACE)) {
                    auto ns = static_cast<ObjNamespace*>(obj.asObj());
                    for (const auto& [k, field] : ns->fields) {
                        if (excludeKeys.count(k)) continue;
                        restDict->set(Value(k), *(field.upval->location));
                    }
                } else if (obj.isClass()) {
                    auto cls = static_cast<ObjClass*>(obj.asObj());
                    while (cls) {
                        for (const auto& [k, prop] : cls->properties) {
                            if (prop.is_local) continue;
                            if (isReservedInternalName(k)) continue;
                            if (excludeKeys.count(k)) continue;
                            if (restDict->keyMap.find(Value(k)) == restDict->keyMap.end()) {
                                restDict->set(Value(k), prop.val);
                            }
                        }
                        cls = cls->parent;
                    }
                }
                break;
            }
            case OpCode::NAMESPACE_BEGIN: {
                ObjNamespace* pending = GcHeap::get().allocate<ObjNamespace>();
                getReg(a) = Value(pending);
                includeNamespaceStack.push_back(pending);
                break;
            }
            case OpCode::BUILD_NAMESPACE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                const std::string& nsName = chunk->constants.data()[b].asString();
                ObjNamespace* pendingIncludes = nullptr;
                if (!includeNamespaceStack.empty()) {
                    pendingIncludes = includeNamespaceStack.back();
                    includeNamespaceStack.pop_back();
                }
                Value existingNs = getReg(a);
                ObjNamespace* ns = existingNs.isObjType(ObjType::NAMESPACE)
                    ? static_cast<ObjNamespace*>(existingNs.asObj())
                    : GcHeap::get().allocate<ObjNamespace>();
                getReg(a) = Value(ns); // ★ 立即 Root 防止 GC 误杀
                ns->name = nsName;
                
                for (int i = 0; i < c; ++i) {
                    Value keyVal = getReg(a + 1 + i * 3);
                    Value fieldVal = getReg(a + 1 + i * 3 + 1);
                    Value isConstVal = getReg(a + 1 + i * 3 + 2);
                    
                    std::string key = keyVal.asString();
                    bool isConst = isConstVal.truthy();
                    if (ns->includedFields.count(key)) {
                        JC2_THROW(RuntimeError, "Include conflict for member '" + key + "'.");
                    }
                    
                    ObjUpVal* upval = GcHeap::get().allocate<ObjUpVal>();
                    upval->closed = fieldVal;
                    upval->location = &upval->closed;
                    ns->fields[key] = { upval, isConst };
                }
                if (pendingIncludes) mergeIncludedNamespace(ns, pendingIncludes);
                break;
            }
            case OpCode::MATRIX_COMP_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                ObjList* acc = GcHeap::get().allocate<ObjList>();
                getReg(a) = Value(acc);
                break;
            }
            case OpCode::MATRIX_COMP_APPEND: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value elem = getReg(b);
                Value m;
                if (elem.isObjType(ObjType::REAL_MATRIX) || elem.isObjType(ObjType::COMPLEX_MATRIX) || elem.isObjType(ObjType::SYM_MATRIX)) {
                    m = elem;
                } else if (elem.isSymbolic()) {
                    m = Value(SymMatrix(1, 1, { elem.asSymbolic() }));
                } else if (elem.isComplex()) {
                    m = Value(ComplexMatrix(1, 1, { elem.asComplex() }));
                } else if (elem.isNumber() || elem.isBigInt() || elem.isObjType(ObjType::FRACTION)) {
                    try {
                        m = Value(RealMatrix(1, 1, { elem.asFloat() }));
                    } catch (...) {
                        JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
                    }
                } else {
                    JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
                }
                GcValueGuard mGuard(m);
                static_cast<ObjList*>(getReg(a).asObj())->vec.push_back(m);
                break;
            }
            case OpCode::MATRIX_COMP_END: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                auto l = static_cast<ObjList*>(getReg(a).asObj());
                auto& vec = l->vec;
                if (vec.empty()) { getReg(a) = Value(RealMatrix(1, 0)); break; }
                
                bool hasComplex = false, hasSymbolic = false;
                for (const auto& v : vec) {
                    if (v.isObjType(ObjType::COMPLEX_MATRIX)) hasComplex = true;
                    if (v.isObjType(ObjType::SYM_MATRIX)) hasSymbolic = true;
                }
                
                try {
                    Value rowResult = Value::none();
                    for (int j = 0; j < static_cast<int>(vec.size()); ++j) {
                        Value cell = vec[j];
                        if (hasSymbolic) {
                            if (cell.isObjType(ObjType::REAL_MATRIX) || cell.isObjType(ObjType::COMPLEX_MATRIX)) {
                                cell = Value(cell.asSymMatrix());
                            }
                        } else if (hasComplex && cell.isObjType(ObjType::REAL_MATRIX)) {
                            cell = Value(cell.asComplexMatrix());
                        }
                        if (rowResult.isNone()) {
                            rowResult = cell;
                        } else {
                            if (hasSymbolic)
                                rowResult = Value(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjSymMatrix*>(cell.asObj())->mat));
                            else if (hasComplex)
                                rowResult = Value(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjComplexMatrix*>(cell.asObj())->mat));
                            else
                                rowResult = Value(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjRealMatrix*>(cell.asObj())->mat));
                        }
                    }
                    getReg(a) = rowResult;
                } catch (const jc::Jc2Error& e) {
                    JC2_THROW(RuntimeError, "Matrix comprehension concatenation failed: " + e.message);
                } catch (...) {
                    JC2_THROW(RuntimeError, "Matrix comprehension concatenation failed.");
                }
                break;
            }
            case OpCode::MAKE_SPREAD: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                ObjSpread* sp = GcHeap::get().allocate<ObjSpread>();
                getReg(a) = Value(sp);
                sp->value = getReg(b);
                sp->isKeyword = (c != 0);
                break;
            }
            case OpCode::BUILD_SLICE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                
                ObjSlice* slice = GcHeap::get().allocate<ObjSlice>();
                getReg(a) = Value(slice); // ★ 立即 Root 防止 GC 误杀
                
                auto readInt = [&](int idx) -> int {
                    Value v = getReg(b + idx);
                    if (v.isNone()) return ObjSlice::SLICE_NONE;
                    int64_t val64 = 0;
                    if (v.isInt32()) {
                        val64 = v.asInt32();
                    } else if (v.isFloat()) {
                        val64 = static_cast<int64_t>(std::round(v.asFloatRaw()));
                    } else if (v.isBigInt()) {
                        try {
                            val64 = v.asBigInt().toInt64();
                        } catch (...) {
                            JC2_THROW(ValueError, "slice absolute value exceeds 2^31-1.");
                        }
                    } else {
                        val64 = static_cast<int64_t>(std::round(v.asFloat()));
                    }
                    if (val64 > 2147483647LL || val64 < -2147483647LL) {
                        JC2_THROW(ValueError, "slice absolute value exceeds 2^31-1.");
                    }
                    return static_cast<int>(val64);
                };
                
                slice->start = readInt(0);
                slice->end = readInt(1);
                slice->step = readInt(2);
                break;
            }
            case OpCode::DEFER: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                deferStack.push_back(getReg(a).asFunction());
                break;
            }
            case OpCode::RUN_DEFERS: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (!frame->deferRunActive) {
                    frame->pendingDefers = a;
                    frame->deferRunActive = true;
                }
                if (frame->pendingDefers > 0) {
                    if (deferStack.empty()) {
                        JC2_THROW(RuntimeError, "defer stack underflow.");
                    }
                    --frame->pendingDefers;
                    ObjClosure* closure = deferStack.back();
                    deferStack.pop_back();
                    frame->ip = op_ip;
                    Invocation deferInv;
                    deferInv.fnIdx = closure->compiledFnIndex;
                    deferInv.closure = closure;
                    deferInv.sink.kind = ReturnSink::Kind::Value;
                    int deferDepth = pushInvocationFrame(deferInv);
                    frames[deferDepth].returnRegister = -1;
                    frame = &frames[deferDepth];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    break;
                }
                frame->deferRunActive = false;
                break;
            }
            case OpCode::INCLUDE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value included = getReg(b);
                if (!included.isObjType(ObjType::NAMESPACE)) {
                    JC2_THROW(RuntimeError, "include expects a namespace.");
                }
                if (includeNamespaceStack.empty()) {
                    JC2_THROW(RuntimeError, "include: no current module namespace.");
                }
                mergeIncludedNamespace(includeNamespaceStack.back(),
                                       static_cast<ObjNamespace*>(included.asObj()));
                getReg(a) = Value::none();
                break;
            }
            case OpCode::IMPORT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                Value pathVal = getReg(b);
                if (!pathVal.isString()) JC2_THROW(RuntimeError, "import requires a string path.");
                getReg(a) = execImport(pathVal.asString(), c != 0);
                break;
            }
            case OpCode::ASSERT_PARAM_TYPE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                execAssertParamType(getReg(a), b, c);
                break;
            }
            case OpCode::ASSERT_RETURN_TYPE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                execAssertReturnType(getReg(a));
                break;
            }
            case OpCode::ASSERT_TYPE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                execAssertType(getReg(a), getReg(b), c);
                break;
            }
            case OpCode::MATCH_TYPE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                Value val = getReg(b);
                Value typeVal = getReg(c);
                if (typeVal.isClass()) {
                    ObjClass* expectedClass = static_cast<ObjClass*>(typeVal.asObj());
                    bool matched = val.isInstance() && val.asInstance()->classDef->conformsTo(expectedClass);
                    getReg(a) = Value(matched);
                } else {
                    if (!typeVal.isType()) JC2_THROW(TypeError, "Expected a type object.");
                    getReg(a) = Value(checkValueType(val, static_cast<ObjTypeDef*>(typeVal.asObj())));
                }
                break;
            }
            case OpCode::IS_SUBSET: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                getReg(a) = opIsSubset(getReg(b), getReg(c));
                break;
            }
            case OpCode::MATCH_INIT: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value val = getReg(b);
                if (val.isInstance()) {
                    auto [method, owner] = findDunder(val, "__match__");
                    if (method) {
                        Value view = callDunder(val, method, owner, {});
                        if (view.as_bits != val.as_bits) {
                            getReg(a) = view;
                            break;
                        }
                    }
                }
                getReg(a) = val;
                break;
            }
            case OpCode::MATCH_SHAPE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                const auto& sp = chunk->shapePatterns.data()[c];
                uint32_t minRows = sp.minRows;
                uint32_t maxRows = sp.maxRows;
                uint32_t minCols = sp.minCols;
                uint32_t maxCols = sp.maxCols;
                uint8_t exactMask = sp.exactMask;
                Value val = getReg(b);
                bool matched = false;
                
                bool is1DPattern = (exactMask & 2) != 0;

                if (val.isObjType(ObjType::LIST)) {
                    if (is1DPattern) {
                        uint32_t len = static_cast<uint32_t>(static_cast<ObjList*>(val.asObj())->vec.size());
                        matched = (len >= minCols && (maxCols == 0xFFFFFFFF || len <= maxCols));
                    }
                } else if (val.isObjType(ObjType::REAL_MATRIX)) {
                    const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
                    if (is1DPattern) {
                        matched = false;
                    } else {
                        bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
                        bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
                        if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
                        else matched = rMatch && cMatch;
                    }
                } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
                    const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
                    if (is1DPattern) {
                        matched = false;
                    } else {
                        bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
                        bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
                        if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
                        else matched = rMatch && cMatch;
                    }
                } else if (val.isObjType(ObjType::SYM_MATRIX)) {
                    const auto& m = static_cast<ObjSymMatrix*>(val.asObj())->mat;
                    if (is1DPattern) {
                        matched = false;
                    } else {
                        bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
                        bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
                        if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
                        else matched = rMatch && cMatch;
                    }
                }
                getReg(a) = Value(matched);
                break;
            }
            case OpCode::INVOKE:
            case OpCode::TAIL_INVOKE:
            case OpCode::INVOKE_PRIVATE:
            case OpCode::TAIL_INVOKE_PRIVATE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                bool isTailCall = (op == OpCode::TAIL_INVOKE || op == OpCode::TAIL_INVOKE_PRIVATE);
                bool isPrivate = (op == OpCode::INVOKE_PRIVATE || op == OpCode::TAIL_INVOKE_PRIVATE);
                frame->ip = ip;
                int prevIp = ip;
                
                InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches.data()[c]);
                std::string methodName = chunk->constants.data()[ic.nameIdx].asString();
                
                int kwArgc = pendingKwArgc;
                pendingKwArgc = 0;


                execInvoke(a, b, kwArgc, c, isTailCall, -1, isPrivate, op_ip);
                if (frame->operation) break;
                
                if (isTailCall && frame->ip == prevIp) {
                    Value res = std::move(getReg(a));
                    auto tailResult = finishTailReturn(std::move(res));
                    if (tailResult) return *tailResult;
                } else {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                }
                break;
            }
            case OpCode::INVOKE_FALLBACK:
            case OpCode::TAIL_INVOKE_FALLBACK: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                bool isTailCall = (op == OpCode::TAIL_INVOKE_FALLBACK);
                frame->ip = ip;
                int prevIp = ip;
                int kwArgc = pendingKwArgc;
                pendingKwArgc = 0;
                execInvoke(a, b, kwArgc, c, isTailCall, 1, false, op_ip);
                if (frame->operation) break;
                if (isTailCall && frame->ip == prevIp) {
                    Value res = std::move(getReg(a));
                    while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
                        exceptionHandlers.pop_back();
                    }
                    closeUpvalues(frame->registerBase);
                    int targetReg = frame->returnRegister;
                    bool isInit = (frame->function && frame->function->name == "init");
                    Value selfCtx = frame->selfContext;

                    int clearBase = frame->registerBase;
                    int clearCount = frame->function->localCount + frame->function->refCount;
                    for (int i = 0; i < clearCount; ++i) {
                        registers[clearBase + i] = Value::none();
                    }
                    frame->jitReturnSlot = Value::none();
                    frame->selfContext = Value::none();
                    frame->classContext = Value::none();

                    frameCount--;
                    deliverToOperationOwner(res);
                    if (frameCount <= targetFrameDepth) return res;
                    
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    
                    if (targetReg >= 0) {
                        if (isInit) getReg(targetReg) = selfCtx.isNone() ? res : selfCtx;
                        else getReg(targetReg) = res;
                    }
                } else {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                }
                break;
            }
            case OpCode::GET_SUPER: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                const std::string& field = chunk->constants.data()[c].asString();
                Value selfVal = getReg(b);
                if (!selfVal.isInstance()) errSuperInstanceContext();
                
                Value classVal = frame->classContext;
                if (!classVal.isClass()) errSuperClassContext();
                auto currentClass = static_cast<ObjClass*>(classVal.asObj());
                auto parentClass = currentClass->parent;
                if (!parentClass) errNoParentClass();
                
                ObjClosure* rawMethod = nullptr;
                ObjClass* ownerClass = nullptr;
                // ★ 生命周期钩子不在成员表里：super.init / super.finalize 直接取父类链上的槽位
                if (field == JC2_USER_INIT_NAME) {
                    rawMethod = parentClass->findInitUp();
                } else if (field == "<finalize>") {
                    rawMethod = parentClass->findFinalizeUp(&ownerClass);
                } else {
                    auto cls = parentClass;
                    while (cls) {
                        auto it = cls->properties.find(field);
                        if (it != cls->properties.end() && !it->second.is_local && it->second.val.isFunctionClosure()) {
                            rawMethod = it->second.val.asFunction();
                            ownerClass = cls;
                            break;
                        }
                        cls = cls->parent;
                    }
                }
                if (!rawMethod) JC2_THROW(RuntimeError, "Parent class has no method '" + field + "'.");
                
                
                getReg(a) = Value(rawMethod);
                break;
            }
            case OpCode::SUPER_INVOKE:
            case OpCode::TAIL_SUPER_INVOKE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                bool isTailCall = (op == OpCode::TAIL_SUPER_INVOKE);
                frame->ip = ip;
                int prevIp = ip;
                int kwArgc = pendingKwArgc;
                pendingKwArgc = 0;
                execSuperInvoke(a, b, kwArgc, c, isTailCall);
                if (isTailCall && frame->ip == prevIp) {
                    Value res = std::move(getReg(a));
                    while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
                        exceptionHandlers.pop_back();
                    }
                    closeUpvalues(frame->registerBase);
                    int targetReg = frame->returnRegister;
                    bool isInit = (frame->function && frame->function->name == "init");
                    Value selfCtx = frame->selfContext;

                    int clearBase = frame->registerBase;
                    int clearCount = frame->function->localCount + frame->function->refCount;
                    for (int i = 0; i < clearCount; ++i) {
                        registers[clearBase + i] = Value::none();
                    }
                    frame->jitReturnSlot = Value::none();
                    frame->selfContext = Value::none();
                    frame->classContext = Value::none();

                    frameCount--;
                    deliverToOperationOwner(res);
                    if (frameCount <= targetFrameDepth) return res;
                    
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    
                    if (targetReg >= 0) {
                        if (isInit) getReg(targetReg) = selfCtx.isNone() ? res : selfCtx;
                        else getReg(targetReg) = res;
                    }
                } else {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                }
                break;
            }
            case OpCode::GET_SELF: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (frame->selfContext.isNone()) JC2_THROW(RuntimeError, "'self' accessed outside of context.");
                getReg(a) = frame->selfContext;
                break;
            }
            case OpCode::GET_CURRENT_CLOSURE: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                getReg(a) = Value(frame->closure);
                break;
            }
            case OpCode::CALL:
            case OpCode::TAIL_CALL: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                
                if (c > 0) {
                    Value& arg1 = getReg(b + 1);
                    if (arg1.isInt32()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x01;
                    else if (arg1.isFloat()) const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x02;
                    else const_cast<Chunk*>(chunk)->typeFeedback[op_ip] |= 0x80;
                }

                bool isTailCall = (op == OpCode::TAIL_CALL);
                frame->ip = ip; // 保存当前 IP
                int prevIp = ip;
                int kwArgc = pendingKwArgc;
                bool mappingSuspended = false;
                if (kwArgc > 0) {
                    int posArgc = c - 2 * kwArgc;
                    for (int i = 0; i < kwArgc && posArgc >= 0; ++i) {
                        Value kwName = getReg(b + 1 + posArgc + i * 2);
                        if (!kwName.isSpread()) continue;
                        auto* spread = static_cast<ObjSpread*>(kwName.asObj());
                        if (!spread->isKeyword) continue;
                        Value kwVal = getReg(b + 1 + posArgc + i * 2 + 1);
                        if (!kwVal.isInstance()) continue;
                        auto [mapMethod, mapOwner] = findDunder(kwVal, "__mapping__");
                        if (!mapMethod || !mapMethod->isBytecode()) continue;
                        int dst = b + 1 + posArgc + i * 2 + 1;
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(kwVal, mapMethod, mapOwner, {}, dst,
                                                   ProtocolContinuation::CallMappingRetry,
                                                   depth, op_ip, dst, 1, kwArgc)) {
                            pendingKwArgc = 0;
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            mappingSuspended = true;
                            break;
                        }
                    }
                }
                if (mappingSuspended) break;
                if (kwArgc >= 0) {
                    int posArgc = c - 2 * kwArgc;
                    for (int i = 0; i < posArgc; ++i) {
                        Value spreadVal = getReg(b + 1 + i);
                        if (!spreadVal.isSpread()) continue;
                        auto* spread = static_cast<ObjSpread*>(spreadVal.asObj());
                        if (spread->isKeyword || !spread->value.isInstance()) continue;
                        auto [unpackMethod, unpackOwner] = findDunder(spread->value, "__unpack__");
                        if (!unpackMethod || !unpackMethod->isBytecode()) continue;
                        int depth = -1;
                        frame->ip = ip;
                        if (scheduleProtocolDunder(spread->value, unpackMethod, unpackOwner, {},
                                                   -1, ProtocolContinuation::UnpackSpread,
                                                   depth, op_ip, -1, 1, kwArgc, spread)) {
                            pendingKwArgc = 0;
                            frame = &frames[depth];
                            chunk = frame->chunk;
                            code = chunk->code.data();
                            frameRegs = &registers[frame->registerBase];
                            ip = frame->ip;
                            mappingSuspended = true;
                            break;
                        }
                    }
                }
                if (mappingSuspended) break;
                pendingKwArgc = 0;


                execCall(b, c, kwArgc, a, isTailCall, Value::none(), ip);
                if (frame->operation) break;
                if (isTailCall && frame->ip == prevIp) {
                    Value res = std::move(getReg(a));
                    while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
                        exceptionHandlers.pop_back();
                    }
                    closeUpvalues(frame->registerBase);
                    int targetReg = frame->returnRegister;
                    bool isInit = (frame->function && frame->function->name == "init");
                    Value selfCtx = frame->selfContext;

                    int clearBase = frame->registerBase;
                    int clearCount = frame->function->localCount + frame->function->refCount;
                    for (int i = 0; i < clearCount; ++i) {
                        registers[clearBase + i] = Value::none();
                    }
                    frame->jitReturnSlot = Value::none();
                    frame->selfContext = Value::none();
                    frame->classContext = Value::none();

                    frameCount--;
                    deliverToOperationOwner(res);
                    if (frameCount <= targetFrameDepth) return res;
                    
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    // ★ 必须恢复调用方保存的 ip：尾调用到原生函数 / 类构造时被调方没有替换
                    //   当前帧，这里弹回上一层后若不切回 ip，会拿旧偏移在新 chunk 里跑。
                    ip = frame->ip;

                    if (targetReg >= 0) {
                        if (isInit) getReg(targetReg) = selfCtx.isNone() ? res : selfCtx;
                        else getReg(targetReg) = res;
                    }
                } else {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                }
                break;
            }
            case OpCode::YIELD: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                Value yielded = getReg(b);
                if (cancelingTask) {
                    JC2_THROW(RuntimeError, "task cancelled during defer.");
                }
                if (runningTask && frameCount > taskRootDepth) {
                    frame->ip = ip;
                    suspendTask(runningTask, yielded, a);
                    return yielded;
                }
                JC2_THROW(RuntimeError, "yield outside an execution body.");
            }
            case OpCode::SPAWN: {
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                if (b == ESCAPE_NORMAL_8) b = FETCH_EXTRA();
                if (c == ESCAPE_NORMAL_8) c = FETCH_EXTRA();
                Value callee = getReg(b);
                if (!callee.isFunctionClosure()) {
                    JC2_THROW(TypeError, "spawn expects a function.");
                }
                auto* task = GcHeap::get().allocate<ObjTask>();
                auto* state = new TaskState();
                state->closure = callee.asFunction();
                if (c > 0 && c < static_cast<int>(chunk->constants.size())) {
                    Value label = chunk->constants.data()[c];
                    if (label.isString()) state->label = label.asString();
                }
                task->state = state;
                getReg(a) = Value(task);
                break;
            }
            case OpCode::RETURN: {
                if (frame->exceptionDeferFrame) {
                    frameCount--;
                    if (scheduleExceptionDefer()) {
                        frame = &frames[frameCount - 1];
                        chunk = frame->chunk;
                        code = chunk->code.data();
                        frameRegs = &registers[frame->registerBase];
                        ip = frame->ip;
                        break;
                    }
                    finishExceptionUnwind();
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    break;
                }
                if (frame->failureDeferFrame) {
                    frameCount--;
                    if (continueTaskFailureDefer()) {
                        frame = &frames[frameCount - 1];
                        chunk = frame->chunk;
                        code = chunk->code.data();
                        frameRegs = &registers[frame->registerBase];
                        ip = frame->ip;
                        break;
                    }
                }
                if (a == ESCAPE_NORMAL_8) a = FETCH_EXTRA();
                Value res;
                if (frame->hasPendingReturn) {
                    res = frame->pendingReturnValue;
                    frame->hasPendingReturn = false;
                    frame->pendingReturnValue = Value::none();
                } else {
                    res = getReg(a);
                }
                // Run remaining defers as explicit frames.  The owner frame
                // stays alive at this RETURN instruction so a defer may yield
                // and be resumed without unwinding the owner's C++ path.
                if (deferStack.size() > static_cast<size_t>(frame->deferBase)) {
                    if (!frame->hasPendingReturn) {
                        frame->pendingReturnValue = res;
                        frame->hasPendingReturn = true;
                    }
                    ObjClosure* deferClosure = deferStack.back();
                    deferStack.pop_back();
                    frame->ip = op_ip;
                    Invocation deferInv;
                    deferInv.fnIdx = deferClosure->compiledFnIndex;
                    deferInv.closure = deferClosure;
                    deferInv.sink.kind = ReturnSink::Kind::Value;
                    int deferDepth = pushInvocationFrame(deferInv);
                    frames[deferDepth].returnRegister = -1;
                    frame = &frames[deferDepth];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    break;
                }
                // ★ 构造完成点：正在构造的那个 init 帧返回 ⇒ 立刻检查省略初值的成员是否已赋值
                if (frame->checkRequiredOnReturn) {
                    frame->checkRequiredOnReturn = false;
                    if (frame->selfContext.isInstance()) {
                        checkRequiredMembersInitialized(frame->selfContext.asInstance()->classDef,
                                                       frame->selfContext);
                    }
                }
                // Keep the local register intact while defers run: a deferred
                // `ref` upvalue may point at the same register as the return
                // value, and moving it out would turn that upvalue into none.

                // Save the current instruction before leaving this frame; a
                // traceback from a deferred closure reports this line.
                frame->ip = ip;
            
                while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= frameCount - 1) {
                    exceptionHandlers.pop_back();
                }
                
                closeUpvalues(frame->registerBase);
                
                int targetReg = frame->returnRegister;
                bool isInit = (frame->function && frame->function->name == "init");
                Value selfCtx = frame->selfContext;

                profileFrameEnd(frame);

                int clearBase = frame->registerBase;
                int clearCount = frame->function->localCount + frame->function->refCount;
                for (int i = 0; i < clearCount; ++i) {
                    registers[clearBase + i] = Value::none();
                }
                frame->jitReturnSlot = Value::none();
                frame->selfContext = Value::none();
                frame->classContext = Value::none();

                frameCount--;
                // ★ init 帧的返回值语义：构造完成的实例由 selfCtx 提供（与下面写回 targetReg 的分支一致）。
                //   必须在【两条出口】之前算好 —— 否则 run(targetFrameDepth) 的调用方（如 JIT 的
                //   jc2_jit_invoke）会拿到 init 的原始返回值（0），而不是构造出的实例。
                Value frameResult = isInit ? (selfCtx.isNone() ? std::move(res) : selfCtx) : std::move(res);
                // 挂起在调用者帧上的查找要拿到被调方的原始返回值；后面的协议转换
                // 只针对 scheduleProtocolDunder 的 continuation，不改变这里的口径。
                deliverToOperationOwner(frameResult);
                int retryIp = -1;
                int retryRegister = -1;
                int iterInitRegister = -1;
                Value iterInitState;
                if (frame->continuation == ProtocolContinuation::Truthiness) {
                    frameResult = Value(evaluateTruthiness(frameResult));
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::NegatedTruthiness) {
                    frameResult = Value(!evaluateTruthiness(frameResult));
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::HasAttrNoThrow) {
                    frameResult = Value(true);
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::BoolRetry) {
                    frameResult = Value(evaluateTruthiness(frameResult));
                    retryIp = frame->continuationResumeIp;
                    retryRegister = frame->continuationResumeRegister;
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::IterInit) {
                    iterInitRegister = frame->continuationResumeRegister;
                    iterInitState = makeIteratorState(frameResult);
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::OrderFallback) {
                    if (evaluateTruthiness(frameResult)) {
                        frameResult = Value(true);
                    } else {
                        retryIp = frame->continuationResumeIp;
                        retryRegister = -1;
                        suppressOrderLtOp = retryIp;
                    }
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::MappingRetry) {
                    retryIp = frame->continuationResumeIp;
                    retryRegister = frame->continuationResumeRegister;
                    suppressMappingOp = retryIp;
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::CompareSign) {
                    frameResult = Value(compareResultSign(frameResult, "__cmp__") *
                                        frame->continuationSign);
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::ComparePredicate) {
                    int sign = compareResultSign(frameResult, "__cmp__") * frame->continuationSign;
                    bool result = false;
                    switch (frame->continuationCompareOp) {
                        case 0: result = sign == 0; break;
                        case 1: result = sign != 0; break;
                        case 2: result = sign < 0; break;
                        case 3: result = sign <= 0; break;
                        case 4: result = sign > 0; break;
                        case 5: result = sign >= 0; break;
                    }
                    frameResult = Value(result);
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::CallMappingRetry) {
                    retryIp = frame->continuationResumeIp;
                    retryRegister = frame->continuationResumeRegister;
                    pendingKwArgc = frame->continuationKwArgc;
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::InvokeGetattr) {
                    hasOverrideInvoke = true;
                    overrideInvokeValue = frameResult;
                    overrideInvokeOwner = frame->continuationOwner;
                    retryIp = frame->continuationResumeIp;
                    retryRegister = -1;
                    pendingKwArgc = frame->continuationKwArgc;
                    frame->continuation = ProtocolContinuation::None;
                } else if (frame->continuation == ProtocolContinuation::UnpackSpread) {
                    if (frame->continuationSpread) {
                        frame->continuationSpread->value = frameResult;
                    }
                    retryIp = frame->continuationResumeIp;
                    retryRegister = -1;
                    pendingKwArgc = frame->continuationKwArgc;
                    frame->continuation = ProtocolContinuation::None;
                }
                if (frameCount <= targetFrameDepth) {
                    return frameResult;
                }
                
                // 恢复调用方帧状态
                frame = &frames[frameCount - 1];
                chunk = frame->chunk;
                code = chunk->code.data();
                frameRegs = &registers[frame->registerBase];
                ip = frame->ip;

                if (iterInitRegister >= 0) {
                    getReg(iterInitRegister) = iterInitState;
                    break;
                }
                if (retryIp >= 0) {
                    if (retryRegister >= 0) getReg(retryRegister) = frameResult;
                    frame->ip = retryIp;
                    ip = retryIp;
                    break;
                }
                if (targetReg >= 0) getReg(targetReg) = frameResult;
                break;
            }
                    default:
                        JC2_THROW(RuntimeError, "Unimplemented opcode " + std::to_string(static_cast<int>(op)));
                }
            }
        } catch (const EngineInterruptError&) {
            throw;
        } catch (const SilentUnwind&) {
            Value noneVal = Value::none();
            if (!handleExceptionUnwind(&noneVal)) {
                throw ValueException(noneVal);
            }
            frame = &frames[frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code.data();
            frameRegs = &registers[frame->registerBase];
            ip = frame->ip;
        } catch (const ValueException& ex) {
            if (isStopIteration(ex.val) && popProtocolFrame(ProtocolContinuation::Next)) continue;
            if (popProtocolFrame(ProtocolContinuation::GetItemNoThrow)) continue;
            if (popProtocolFrame(ProtocolContinuation::GetAttr)) continue;
            if (popProtocolFrame(ProtocolContinuation::HasAttrNoThrow)) continue;
            frame->ip = ip;
            Value errVal = wrapException(nullptr, "Exception", ex.val);
            if (suppressDeferException(errVal)) {
                frame = &frames[frameCount - 1];
                chunk = frame->chunk;
                code = chunk->code.data();
                frameRegs = &registers[frame->registerBase];
                ip = frame->ip;
                continue;
            }
            if (!handleExceptionUnwind(&errVal)) {
                if (scheduleTaskFailureDefer(errVal)) {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    continue;
                }
                throw ValueException(errVal);
            }
            frame = &frames[frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code.data();
            frameRegs = &registers[frame->registerBase];
            ip = frame->ip;
        } catch (const Jc2Error& ex) {
            if (isStopIteration(ex) && popProtocolFrame(ProtocolContinuation::Next)) continue;
            if (popProtocolFrame(ProtocolContinuation::GetItemNoThrow)) continue;
            if (popProtocolFrame(ProtocolContinuation::GetAttr)) continue;
            if (popProtocolFrame(ProtocolContinuation::HasAttrNoThrow)) continue;
            frame->ip = ip;
            Value errVal = wrapException(ex.errorClass, ex.typeName, Value(ex.message));
            if (suppressDeferException(errVal)) {
                frame = &frames[frameCount - 1];
                chunk = frame->chunk;
                code = chunk->code.data();
                frameRegs = &registers[frame->registerBase];
                ip = frame->ip;
                continue;
            }
            if (!handleExceptionUnwind(&errVal)) {
                if (scheduleTaskFailureDefer(errVal)) {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    continue;
                }
                throw ValueException(errVal);
            }
            frame = &frames[frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code.data();
            frameRegs = &registers[frame->registerBase];
            ip = frame->ip;
        } catch (const std::exception& ex) {
            frame->ip = ip;
            Value errVal = wrapException(nullptr, "Exception", Value(ex.what()));
            if (!handleExceptionUnwind(&errVal)) {
                if (scheduleTaskFailureDefer(errVal)) {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    continue;
                }
                throw ValueException(errVal);
            }
            frame = &frames[frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code.data();
            frameRegs = &registers[frame->registerBase];
            ip = frame->ip;
        } catch (...) {
            frame->ip = ip;
            Value errVal = wrapException(nullptr, "Exception", Value("Unknown VM Error"));
            if (!handleExceptionUnwind(&errVal)) {
                if (scheduleTaskFailureDefer(errVal)) {
                    frame = &frames[frameCount - 1];
                    chunk = frame->chunk;
                    code = chunk->code.data();
                    frameRegs = &registers[frame->registerBase];
                    ip = frame->ip;
                    continue;
                }
                throw ValueException(errVal);
            }
            frame = &frames[frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code.data();
            frameRegs = &registers[frame->registerBase];
            ip = frame->ip;
        }
    }
    #undef getReg
}

// ============================================================================
// JIT Runtime Helpers (Step 84)
// ============================================================================

uint64_t jc2_jit_build_list(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjList* list = GcHeap::get().allocate<ObjList>();
    Value res(list);
    GcValueGuard guard(res);
    list->vec.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        list->vec.push_back(Value::fromRawBits(values[i]));
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_dict(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjDict* dict = GcHeap::get().allocate<ObjDict>();
    Value res(dict);
    GcValueGuard guard(res);
    dict->values.reserve(count);
    dict->keyMap.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        dict->set(Value::fromRawBits(values[i * 2]), Value::fromRawBits(values[i * 2 + 1]));
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_set(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjSet* set = GcHeap::get().allocate<ObjSet>();
    Value res(set);
    GcValueGuard guard(res);
    set->keys.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        set->add(Value::fromRawBits(values[i]));
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_matrix(uint64_t* values, int total, uint32_t shapeIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    const auto& shape = chunk->matrixShapes[shapeIdx];
    uint16_t rows = shape.rows;
    const std::vector<uint16_t>& rowCols = shape.rowCols;

    std::vector<Value> vals(total);
    for (int _i = 0; _i < static_cast<int>(total); ++_i) vals[_i] = Value::fromRawBits(values[_i]);

    bool hasComplex = false;
    bool hasSymbolic = false;
    bool hasOther = false;

    auto canBeMatrixElement = [](const Value& v) -> bool {
        return v.isNumber() || v.isObjType(ObjType::BIGINT) || v.isObjType(ObjType::FRACTION) ||
            v.isObjType(ObjType::COMPLEX) ||
            v.isObjType(ObjType::SYMBOLIC) ||
            v.isObjType(ObjType::REAL_MATRIX) || v.isObjType(ObjType::COMPLEX_MATRIX) || 
            v.isObjType(ObjType::SYM_MATRIX);
    };

    for (int ii = 0; ii < total; ++ii) {
        const Value& v = vals[ii];
        if (v.isObjType(ObjType::COMPLEX) || v.isObjType(ObjType::COMPLEX_MATRIX)) hasComplex = true;
        if (v.isSymbolic() || v.isObjType(ObjType::SYM_MATRIX)) hasSymbolic = true;
        if (!canBeMatrixElement(v)) {
            hasOther = true;
        } else if (v.isObjType(ObjType::BIGINT) || v.isObjType(ObjType::FRACTION)) {
            try { v.asFloat(); } catch (...) { 
                if (!hasSymbolic) hasOther = true; 
            }
        }
    }

    Value result;

    if (hasOther) {
        JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
    } else {
        // 统一拼接：标量当 1×1 矩阵，先每行 integR，再各行 integC
        auto extractCell = [&](Value& cell) {
            if (!cell.isObjType(ObjType::REAL_MATRIX) && !cell.isObjType(ObjType::COMPLEX_MATRIX) && !cell.isObjType(ObjType::SYM_MATRIX)) {
                if (hasSymbolic) {
                    cell = Value(SymMatrix(1, 1, { cell.asSymbolic() }));
                } else if (hasComplex) {
                    cell = Value(ComplexMatrix(1, 1, { cell.asComplex() }));
                } else {
                    cell = Value(RealMatrix(1, 1, { cell.asFloat() }));
                }
            }
            if (hasSymbolic) {
                if (cell.isObjType(ObjType::REAL_MATRIX) || cell.isObjType(ObjType::COMPLEX_MATRIX)) {
                    cell = Value(cell.asSymMatrix());
                }
            } else if (hasComplex && cell.isObjType(ObjType::REAL_MATRIX)) {
                cell = Value(cell.asComplexMatrix());
            }
        };

        try {
            int idx = 0;
            Value matResult = Value::none();
            for (int i = 0; i < rows; ++i) {
                Value rowResult = Value::none();
                int cols = rowCols[i];
                for (int j = 0; j < cols; ++j) {
                    Value cell = vals[idx++];
                    extractCell(cell);
                    if (rowResult.isNone()) {
                        rowResult = cell;
                    } else {
                        if (hasSymbolic) rowResult = Value(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjSymMatrix*>(cell.asObj())->mat));
                        else if (hasComplex) rowResult = Value(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjComplexMatrix*>(cell.asObj())->mat));
                        else rowResult = Value(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjRealMatrix*>(cell.asObj())->mat));
                    }
                }
                if (matResult.isNone()) {
                    matResult = rowResult;
                } else {
                    if (hasSymbolic) matResult = Value(static_cast<ObjSymMatrix*>(matResult.asObj())->mat.integC(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat));
                    else if (hasComplex) matResult = Value(static_cast<ObjComplexMatrix*>(matResult.asObj())->mat.integC(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat));
                    else matResult = Value(static_cast<ObjRealMatrix*>(matResult.asObj())->mat.integC(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat));
                }
            }
            result = matResult;
        } catch (const jc::Jc2Error& e) {
            JC2_THROW(RuntimeError, "Block matrix concatenation failed: " + e.message);
        } catch (...) {
            JC2_THROW(RuntimeError, "Block matrix concatenation failed.");
        }
    }
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_slice(uint64_t start_bits, uint64_t stop_bits, uint64_t step_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjSlice* slice = GcHeap::get().allocate<ObjSlice>();
    Value res(slice);
    GcValueGuard guard(res);
    
    auto readInt = [&](const Value& v) -> int {
        if (v.isNone()) return ObjSlice::SLICE_NONE;
        int64_t val64 = 0;
        if (v.isInt32()) {
            val64 = v.asInt32();
        } else if (v.isFloat()) {
            val64 = static_cast<int64_t>(std::round(v.asFloatRaw()));
        } else if (v.isBigInt()) {
            try {
                val64 = v.asBigInt().toInt64();
            } catch (...) {
                JC2_THROW(ValueError, "slice absolute value exceeds 2^31-1.");
            }
        } else {
            val64 = static_cast<int64_t>(std::round(v.asFloat()));
        }
        if (val64 > 2147483647LL || val64 < -2147483647LL) {
            JC2_THROW(ValueError, "slice absolute value exceeds 2^31-1.");
        }
        return static_cast<int>(val64);
    };
    
    slice->start = readInt(Value::fromRawBits(start_bits));
    slice->end = readInt(Value::fromRawBits(stop_bits));
    slice->step = readInt(Value::fromRawBits(step_bits));
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_class(uint32_t nameIdx, const Chunk* chunk, int isTrait) {
    JIT_CALLOUT_TRY
    const std::string& name = chunk->constants[nameIdx].asString();
    auto cls = GcHeap::get().allocate<ObjClass>();
    cls->name = name;
    cls->isTrait = (isTrait != 0);
    Value res(cls);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_dict_init() {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    ObjDict* dict = GcHeap::get().allocate<ObjDict>();
    Value res(dict);
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_dict_append(uint64_t dict_bits, uint64_t key_bits, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    
    Value dictVal = Value::fromRawBits(dict_bits);
    Value keyVal = Value::fromRawBits(key_bits);
    Value valVal = Value::fromRawBits(val_bits);
    
    if (dictVal.isObjType(ObjType::DICT)) {
        static_cast<ObjDict*>(dictVal.asObj())->set(keyVal, valVal);
    } else {
        JC2_THROW(RuntimeError, "DICT_APPEND target is not a dict.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_ref_param(uint32_t bx) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (frame->refParamsBase == -1) JC2_THROW(RuntimeError, "Invalid ref param index.");
    Value res = vm->readUpvalue(static_cast<ObjUpVal*>(vm->getRegisters()[frame->refParamsBase + bx].asObj()));
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_ref_param(uint32_t bx, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (frame->refParamsBase == -1) JC2_THROW(RuntimeError, "Invalid ref param index.");
    Value val = Value::fromRawBits(val_bits);
    vm->writeUpvalue(static_cast<ObjUpVal*>(vm->getRegisters()[frame->refParamsBase + bx].asObj()), val);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_set_global(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    Value val = Value::fromRawBits(val_bits);
    
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
    
    vm->setGlobal(name, val);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_global(uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    
    if (name == "<class>") {
        ic.cachedGlobalSlot = -2;
        Value ctx = vm->getCurrentFrame()->classContext;
        if (ctx.isNone()) JC2_THROW(RuntimeError, "'class' accessed outside of context.");
        vm->getCurrentFrame()->jitReturnSlot = ctx;
        return ctx.as_bits;
    }
    
    Value val = vm->getGlobal(name);
    if (!val.isNone()) {
        vm->getCurrentFrame()->jitReturnSlot = val;
        return val.as_bits;
    }
    
    Value builtinVal = vm->getBuiltinValue(name);
    if (builtinVal.isNone()) builtinVal = vm->getBuiltinClosure(name);
    if (!builtinVal.isNone()) {
        vm->setGlobal(name, builtinVal);
        vm->getCurrentFrame()->jitReturnSlot = builtinVal;
        return builtinVal.as_bits;
    }
    
    JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_build_namespace(uint64_t* values, uint32_t count, uint32_t nameIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    int base = frame->registerBase;
    const std::string& nsName = chunk->constants[nameIdx].asString();
    ObjNamespace* ns = GcHeap::get().allocate<ObjNamespace>();
    Value res(ns);
    GcValueGuard guard(res);
    ns->name = nsName;
    
    for (uint32_t i = 0; i < count; ++i) {
        Value keyVal = Value::fromRawBits(values[i * 3]);
        Value slotVal = Value::fromRawBits(values[i * 3 + 1]);
        Value isConstVal = Value::fromRawBits(values[i * 3 + 2]);
        
        std::string key = keyVal.asString();
        int slot = static_cast<int>(slotVal.asFloat());
        bool isConst = isConstVal.truthy();
        
        ObjUpVal* upval = vm->captureUpvaluePublic(base + slot);
        ns->fields[key] = { upval, isConst };
    }
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_concat_strings(uint64_t* values, uint32_t count) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    bool allStrings = true;
    size_t totalLen = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Value v = Value::fromRawBits(values[i]);
        if (v.isString()) {
            totalLen += v.asString().size();
        } else {
            allStrings = false;
            break;
        }
    }
    
    std::string result;
    if (allStrings) {
        result.reserve(totalLen);
        for (uint32_t i = 0; i < count; ++i) {
            result += Value::fromRawBits(values[i]).asString();
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            Value v = Value::fromRawBits(values[i]);
            if (v.isString()) {
                result += v.asString();
            } else {
                std::ostringstream oss;
                if (v.isUninit()) oss << "Uninitialized";
                else oss << v;
                result += oss.str();
            }
        }
    }
    Value res(result);
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_format_string(uint64_t val_bits, uint32_t specIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(val_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(val_bits);
    const std::string& spec = chunk->constants[specIdx].asString();

    char align = '\0';
    int width = 0;
    int precision = -1;
    char type = '\0';
    size_t si = 0;
    if (si < spec.size() && (spec[si] == '<' || spec[si] == '>' || spec[si] == '^'))
        align = spec[si++];
    while (si < spec.size() && spec[si] >= '0' && spec[si] <= '9')
        width = width * 10 + (spec[si++] - '0');
    if (si < spec.size() && spec[si] == '.') {
        si++; precision = 0;
        while (si < spec.size() && spec[si] >= '0' && spec[si] <= '9')
            precision = precision * 10 + (spec[si++] - '0');
    }
    if (si < spec.size()) type = spec[si++];

    std::ostringstream oss;
    if (type == 'f' || type == 'e') {
        if (precision >= 0) oss << std::fixed << std::setprecision(precision);
        if (type == 'e') oss << std::scientific;
        oss << val.asFloat();
    }
    else if (type == 'd') { oss << static_cast<int64_t>(std::round(val.asFloat())); }
    else if (type == 'x') { oss << std::hex << static_cast<int64_t>(std::round(val.asFloat())); }
    else { oss << val; }

    std::string result = oss.str();
    if (width > 0 && static_cast<int>(result.size()) < width) {
        int pad = width - static_cast<int>(result.size());
        if (align == '<') result += std::string(pad, ' ');
        else if (align == '^') {
            int l = pad / 2, r = pad - l;
            result = std::string(l, ' ') + result + std::string(r, ' ');
        }
        else result = std::string(pad, ' ') + result;
    }
    Value res(result);
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_prop(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(obj_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    
    Value obj = Value::fromRawBits(obj_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        const PropFlags pdesc = inst->propFlags(keyVal.asString());
        if (inst->ownHas(keyVal.asString()) && !inst->propFlags(keyVal.asString()).is_local) {vm->getCurrentFrame()->jitReturnSlot = *inst->ownGet(keyVal.asString());
            return inst->ownGet(keyVal.asString())->as_bits;}

    } else if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
            if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                vm->getCurrentFrame()->jitReturnSlot = d->values[ic.cachedFieldIndex];
                return d->values[ic.cachedFieldIndex].as_bits;
            }
        }
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(it->second);
            vm->getCurrentFrame()->jitReturnSlot = d->values[it->second];
            return d->values[it->second].as_bits;
        }
    }

    const std::string& field = keyVal.asString();
    bool found = false;
    Value result;
    
    BuiltinType objBt = BuiltinType::UNKNOWN;
    if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
    else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
    else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
    else if (obj.isString()) objBt = BuiltinType::STRING;
    else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
    else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
    else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

    if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
        auto rawMethod = ic.cachedMethod;
        result = Value(rawMethod);
        found = true;
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            auto rawMethod = ic.cachedMethod;
            result = Value(rawMethod);
            found = true;
        }
        if (!found) {
            auto cls = inst->classDef;
            while (cls) {
                const PropertyDescriptor* it = cls->ownMember(field);
                if (it && !it->is_local && !it->is_static && it->val.isFunctionClosure()) {
                    auto rawMethod = it->val.asFunction();
                    ic.cachedClassId = inst->classDef->classId;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = cls;
                    result = Value(rawMethod);
                    found = true;
                    break;
                }
                cls = cls->parent;
            }
            if (!found) {
                auto [getattrMethod, owner] = vm->findDunder(obj, "__getattr__");
                if (getattrMethod) {
                    try {
                        result = vm->callDunder(obj, getattrMethod, owner, {Value(field)});
                        found = true;
                    } catch (...) {
                        found = false;
                    }
                }
            }
        }
    } else if (!found) {
        ObjClass* nativeProto = nullptr;
        if (objBt == BuiltinType::LIST) nativeProto = vm->listProto;
        else if (objBt == BuiltinType::DICT) nativeProto = vm->dictProto;
        else if (objBt == BuiltinType::SET) nativeProto = vm->setProto;
        else if (objBt == BuiltinType::STRING) nativeProto = vm->stringProto;
        else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = vm->matrixProto;

        if (nativeProto) {
            auto it = nativeProto->properties.find(field);
            if (it != nativeProto->properties.end() && !it->second.is_local) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    ic.cachedBuiltinType = objBt;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = nativeProto;
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
            }
        }
    }
    
    if (!found && obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        auto it = ns->fields.find(field);
        if (it != ns->fields.end()) {
            result = *(it->second.upval->location);
            found = true;
        }
    } else if (!found && obj.isSlice()) {
        Value prop = obj.asSlice()->getProperty(field);
        if (!prop.isUninit()) {
            result = prop;
            found = true;
        }
    } else if (!found && obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            auto it = cls->properties.find(field);
            if (it != cls->properties.end() && !it->second.is_local && it->second.is_static) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
                break;
            }
            cls = cls->parent;
        }
    }
    
    if (!found) {
        if (ic.cachedGlobalSlot == -4) {
            

            result = vm->getBuiltinClosure(field);
            found = true;
        } else {
            if (ic.cachedGlobalSlot >= 0) {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            } else {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            }

            if (!found) {
                const auto& nativeBuiltins = vm->getNativeBuiltins();
                auto nIt = nativeBuiltins.find(field);
                if (nIt != nativeBuiltins.end()) {
                    

                    

                    
                    ic.cachedGlobalSlot = -4;
                    ic.cachedNativeFn = std::make_any<NativeCallable>(nIt->second);
                    
                    result = vm->getBuiltinClosure(field);
                    found = true;
                }
            }
        }
    }

    if (!found) {
        JC2_THROW(RuntimeError, "Property '" + field + "' not found.");
    }
    
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_try_get_prop(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(obj_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    
    Value obj = Value::fromRawBits(obj_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        const PropFlags pdesc = inst->propFlags(keyVal.asString());
        if (inst->ownHas(keyVal.asString()) && !inst->propFlags(keyVal.asString()).is_local) {vm->getCurrentFrame()->jitReturnSlot = *inst->ownGet(keyVal.asString());
            return inst->ownGet(keyVal.asString())->as_bits;}

    } else if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
            if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                vm->getCurrentFrame()->jitReturnSlot = d->values[ic.cachedFieldIndex];
                return d->values[ic.cachedFieldIndex].as_bits;
            }
        }
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(it->second);
            vm->getCurrentFrame()->jitReturnSlot = d->values[it->second];
            return d->values[it->second].as_bits;
        }
    }

    const std::string& field = keyVal.asString();
    bool found = false;
    Value result;
    
    BuiltinType objBt = BuiltinType::UNKNOWN;
    if (obj.isObjType(ObjType::LIST)) objBt = BuiltinType::LIST;
    else if (obj.isObjType(ObjType::DICT)) objBt = BuiltinType::DICT;
    else if (obj.isObjType(ObjType::SET)) objBt = BuiltinType::SET;
    else if (obj.isString()) objBt = BuiltinType::STRING;
    else if (obj.isObjType(ObjType::REAL_MATRIX)) objBt = BuiltinType::REALMAT;
    else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) objBt = BuiltinType::COMPLEXMAT;
    else if (obj.isObjType(ObjType::SYM_MATRIX)) objBt = BuiltinType::SYMMAT;

    if (objBt != BuiltinType::UNKNOWN && ic.cachedBuiltinType == objBt && ic.cachedMethod) {
        auto rawMethod = ic.cachedMethod;
        result = Value(rawMethod);
        found = true;
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        if (ic.cachedClassId == inst->classDef->classId && ic.cachedMethod) {
            auto rawMethod = ic.cachedMethod;
            result = Value(rawMethod);
            found = true;
        }
        if (!found) {
            auto cls = inst->classDef;
            while (cls) {
                const PropertyDescriptor* it = cls->ownMember(field);
                if (it && !it->is_local && !it->is_static && it->val.isFunctionClosure()) {
                    auto rawMethod = it->val.asFunction();
                    ic.cachedClassId = inst->classDef->classId;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = cls;
                    result = Value(rawMethod);
                    found = true;
                    break;
                }
                cls = cls->parent;
            }
            if (!found) {
                auto [getattrMethod, owner] = vm->findDunder(obj, "__getattr__");
                if (getattrMethod) {
                    try {
                        result = vm->callDunder(obj, getattrMethod, owner, {Value(field)});
                        found = true;
                    } catch (...) {
                        found = false;
                    }
                }
            }
        }
    } else if (!found) {
        ObjClass* nativeProto = nullptr;
        if (objBt == BuiltinType::LIST) nativeProto = vm->listProto;
        else if (objBt == BuiltinType::DICT) nativeProto = vm->dictProto;
        else if (objBt == BuiltinType::SET) nativeProto = vm->setProto;
        else if (objBt == BuiltinType::STRING) nativeProto = vm->stringProto;
        else if (objBt == BuiltinType::REALMAT || objBt == BuiltinType::COMPLEXMAT || objBt == BuiltinType::SYMMAT) nativeProto = vm->matrixProto;

        if (nativeProto) {
            auto it = nativeProto->properties.find(field);
            if (it != nativeProto->properties.end() && !it->second.is_local) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    ic.cachedBuiltinType = objBt;
                    ic.cachedMethod = rawMethod;
                    ic.cachedClass = nativeProto;
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
            }
        }
    }
    
    if (!found && obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        auto it = ns->fields.find(field);
        if (it != ns->fields.end()) {
            result = *(it->second.upval->location);
            found = true;
        }
    } else if (!found && obj.isSlice()) {
        Value prop = obj.asSlice()->getProperty(field);
        if (!prop.isUninit()) {
            result = prop;
            found = true;
        }
    } else if (!found && obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            auto it = cls->properties.find(field);
            if (it != cls->properties.end() && !it->second.is_local && it->second.is_static) {
                if (it->second.val.isFunctionClosure()) {
                    auto rawMethod = it->second.val.asFunction();
                    result = Value(rawMethod);
                } else {
                    result = it->second.val;
                }
                found = true;
                break;
            }
            cls = cls->parent;
        }
    }
    
    if (!found) {
        if (ic.cachedGlobalSlot == -4) {
            

            result = vm->getBuiltinClosure(field);
            found = true;
        } else {
            if (ic.cachedGlobalSlot >= 0) {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            } else {
                Value gVal = vm->getGlobal(field);
                if (gVal.isFunctionClosure()) {
                

                    result = Value(gVal.asFunction());
                    found = true;
                } else if (gVal.isType() || gVal.isClass()) {
                    result = gVal;
                    found = true;
                }
            }

            if (!found) {
                const auto& nativeBuiltins = vm->getNativeBuiltins();
                auto nIt = nativeBuiltins.find(field);
                if (nIt != nativeBuiltins.end()) {
                    

                    

                    
                    ic.cachedGlobalSlot = -4;
                    ic.cachedNativeFn = std::make_any<NativeCallable>(nIt->second);
                    
                    result = vm->getBuiltinClosure(field);
                    found = true;
                }
            }
        }
    }

    if (!found) {
        result = Value::uninit();
    }
    
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

// ============================================================================
// opIn / opMatchType 辅助方法 + IN / IMPORT / MATCH_TYPE 的 callout
// ============================================================================
// ============================================================================
// opIterInit / opIterNext 辅助方法 + ITER_INIT / ITER_NEXT / ASSERT_PARAM_TYPE 的 callout
// ============================================================================
Value VM::opIterInit(Value iterable, uint8_t destructFlag) {
    if (iterable.isTask()) {
        return taskIteratorInit(static_cast<ObjTask*>(iterable.asObj()));
    }
    if (iterable.isInstance()) {
        auto [method, owner] = findDunder(iterable, DUNDER_ITER);
        if (method) {
            Value iterObj = callDunder(iterable, method, owner, {});
            GcValueGuard iterGuard(iterObj);
            ObjList* state = GcHeap::get().allocate<ObjList>();
            state->vec.push_back(iterObj);
            if (iterObj.isInstance() && iterObj.asInstance()->c_nativeNext) {
                state->vec.push_back(Value::none());
            } else {
                auto [nextMethod, nextOwner] = findDunder(iterObj, DUNDER_NEXT);
                if (!nextMethod) JC2_THROW(RuntimeError, "Iterator missing __next__ method.");
                state->vec.push_back(Value(nextMethod));
                state->vec.push_back(Value(nextOwner));
            }
            return Value(state);
        }
    }

    if (iterable.isObjType(ObjType::LIST)) {
        // Snapshot list elements at loop entry. A live index iterator would
        // follow appends forever (`for (i in a) a.push(i)`).
        ObjList* snapshot = GcHeap::get().allocate<ObjList>();
        GcObjGuard snapshotGuard(snapshot);
        snapshot->vec = static_cast<ObjList*>(iterable.asObj())->vec;
        snapshot->is_frozen = true;
        ObjList* state = GcHeap::get().allocate<ObjList>();
        state->vec.push_back(Value(snapshot));
        state->vec.push_back(Value::fromInt32(0));
        return Value(state);
    }

    if (iterable.isString() ||
        iterable.isObjType(ObjType::REAL_MATRIX) || iterable.isObjType(ObjType::COMPLEX_MATRIX) ||
        iterable.isObjType(ObjType::SYM_MATRIX)) {
        ObjList* state = GcHeap::get().allocate<ObjList>();
        state->vec.push_back(iterable);
        state->vec.push_back(Value::fromInt32(0));
        return Value(state);
    }

    ObjList* elements = GcHeap::get().allocate<ObjList>();
    Value result(elements); // ★ 立即 Root 防止 GC 误杀

    if (iterable.isObjType(ObjType::DICT)) {
        const auto* d = static_cast<ObjDict*>(iterable.asObj());
        if (destructFlag) {
            for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& key = d->keyAt(_i); const Value& val = d->values[_i];
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(key);
                pair->vec.push_back(val);
                pair->is_frozen = true;
                elements->vec.push_back(Value(pair));
            }
        } else {
            for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& key = d->keyAt(_i);
                elements->vec.push_back(key);
            }
        }
    } else if (iterable.isObjType(ObjType::NAMESPACE)) {
        const auto* ns = static_cast<ObjNamespace*>(iterable.asObj());
        if (destructFlag) {
            for (const auto& [key, field] : ns->fields) {
                ObjList* pair = GcHeap::get().allocate<ObjList>();
                pair->vec.push_back(Value(key));
                pair->vec.push_back(*(field.upval->location));
                pair->is_frozen = true;
                elements->vec.push_back(Value(pair));
            }
        } else {
            for (const auto& [key, field] : ns->fields) {
                elements->vec.push_back(Value(key));
            }
        }
    } else if (iterable.isClass()) {
        const auto* cls = static_cast<ObjClass*>(iterable.asObj());
        std::unordered_set<std::string> seen;
        while (cls) {
            if (destructFlag) {
                for (const auto& [key, prop] : cls->properties) {
                    if (prop.is_local || seen.count(key)) continue;
                    if (isReservedInternalName(key)) continue;
                    seen.insert(key);
                    ObjList* pair = GcHeap::get().allocate<ObjList>();
                    pair->vec.push_back(Value(key));
                    pair->vec.push_back(prop.val);
                    pair->is_frozen = true;
                    elements->vec.push_back(Value(pair));
                }
            } else {
                for (const auto& [key, prop] : cls->properties) {
                    if (prop.is_local || seen.count(key)) continue;
                    if (isReservedInternalName(key)) continue;
                    seen.insert(key);
                    elements->vec.push_back(Value(key));
                }
            }
            cls = cls->parent;
        }
    } else if (iterable.isObjType(ObjType::SET)) {
        const auto* s = static_cast<ObjSet*>(iterable.asObj());
        for (size_t _i = 0; _i < s->storageSize(); ++_i) { if (!s->isAlive(_i)) continue; const Value& val = s->keyAt(_i);
            elements->vec.push_back(val);
        }
    } else if (iterable.isInstance()) {
        auto inst = iterable.asInstance();
        if (destructFlag) {
            inst->ownForEach([&](const std::string& key, const PropertyDescriptor& prop) {
            if (prop.is_local) return;
            if (isReservedInternalName(key)) return;
            ObjList* pair = GcHeap::get().allocate<ObjList>();
            pair->vec.push_back(Value(key));
            pair->vec.push_back(prop.val);
            pair->is_frozen = true;
            elements->vec.push_back(Value(pair));
        });
        } else {
            inst->ownForEach([&](const std::string& key, const PropertyDescriptor& prop) {
            if (prop.is_local) return;
            if (isReservedInternalName(key)) return;
            elements->vec.push_back(Value(key));
        });
        }
    } else {
        JC2_THROW(RuntimeError, "Cannot iterate over this type.");
    }

    ObjList* state = GcHeap::get().allocate<ObjList>();
    state->vec.push_back(Value(elements));
    state->vec.push_back(Value::fromInt32(0));
    return Value(state);
}

Value VM::opIterNext(Value stateVal) {
    auto state = static_cast<ObjList*>(stateVal.asObj());
    if (!state->vec.empty() && state->vec[0].isTask()) {
        return taskIteratorNext(static_cast<ObjTask*>(state->vec[0].asObj()));
    }
    if (state->vec.size() >= 2 && state->vec[1].isInt32()) {
        Value iterTarget = state->vec[0];
        int i = state->vec[1].asInt32();

        if (iterTarget.isObjType(ObjType::LIST)) {
            const auto& elems = static_cast<ObjList*>(iterTarget.asObj())->vec;
            if (i >= static_cast<int>(elems.size())) return Value::uninit();
            Value out = elems[i];
            state->vec[1] = Value::fromInt32(i + 1);
            return out;
        } else if (iterTarget.isString()) {
            ObjString* objStr = iterTarget.asObjString();
            if (i >= static_cast<int>(objStr->charLength)) return Value::uninit();
            if (objStr->isAscii) {
                Value out = Value(std::string(1, objStr->str[i]));
                state->vec[1] = Value::fromInt32(i + 1);
                return out;
            } else {
                int byteOffset = state->vec.size() > 2 ? state->vec[2].asInt32() : 0;
                int charLen = 1;
                unsigned char ch = objStr->str[byteOffset];
                if ((ch & 0xE0) == 0xC0) charLen = 2;
                else if ((ch & 0xF0) == 0xE0) charLen = 3;
                else if ((ch & 0xF8) == 0xF0) charLen = 4;
                Value out = Value(objStr->str.substr(byteOffset, charLen));
                state->vec[1] = Value::fromInt32(i + 1);
                if (state->vec.size() > 2) state->vec[2] = Value::fromInt32(byteOffset + charLen);
                else state->vec.push_back(Value::fromInt32(byteOffset + charLen));
                return out;
            }
        } else if (iterTarget.isObjType(ObjType::REAL_MATRIX)) {
            const auto& m = static_cast<ObjRealMatrix*>(iterTarget.asObj())->mat;
            int len = m.getCols();
            if (i >= len) return Value::uninit();
            std::vector<double> col(m.getRows());
            for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, i);
            state->vec[1] = Value::fromInt32(i + 1);
            return Value(RealMatrix(m.getRows(), 1, col));
        } else if (iterTarget.isObjType(ObjType::COMPLEX_MATRIX)) {
            const auto& m = static_cast<ObjComplexMatrix*>(iterTarget.asObj())->mat;
            int len = m.getCols();
            if (i >= len) return Value::uninit();
            std::vector<Complex> col(m.getRows());
            for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, i);
            state->vec[1] = Value::fromInt32(i + 1);
            return Value(ComplexMatrix(m.getRows(), 1, col));
        } else if (iterTarget.isObjType(ObjType::SYM_MATRIX)) {
            const auto& m = static_cast<ObjSymMatrix*>(iterTarget.asObj())->mat;
            int len = m.getCols();
            if (i >= len) return Value::uninit();
            std::vector<SymExpr> col(m.getRows());
            for (int r = 0; r < m.getRows(); ++r) col[r] = m(r, i);
            state->vec[1] = Value::fromInt32(i + 1);
            return Value(SymMatrix(m.getRows(), 1, col));
        }
    }

    Value iterObj = state->vec[0];
    if (iterObj.isInstance() && iterObj.asInstance()->c_nativeNext) {
        return iterObj.asInstance()->c_nativeNext(iterObj.asInstance());
    } else {
        ObjClosure* method = state->vec[1].asFunction();
        ObjClass* owner = state->vec.size() > 2 ? static_cast<ObjClass*>(state->vec[2].asObj()) : nullptr;
        Value nextVal = callDunder(iterObj, method, owner, {});
        if (nextVal.isNone()) return Value::uninit();
        return nextVal;
    }
}

uint64_t jc2_jit_is_uninit(uint64_t val_bits) {
    Value val = Value::fromRawBits(val_bits);
    return val.isUninit() ? 1 : 0;
}

uint64_t jc2_jit_iter_init(uint64_t iterable_bits, uint32_t c) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(iterable_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value result = vm->opIterInit(Value::fromRawBits(iterable_bits), (uint8_t)c);
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_iter_next(uint64_t state_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(state_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value result = vm->opIterNext(Value::fromRawBits(state_bits));
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_assert_param_type(uint64_t a_bits, uint32_t b, uint32_t c) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    vm->execAssertParamType(Value::fromRawBits(a_bits), (int)b, c);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_assert_type(uint64_t a_bits, uint64_t b_bits, uint32_t c) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    vm->execAssertType(Value::fromRawBits(a_bits), Value::fromRawBits(b_bits), c);
    JIT_CALLOUT_CATCH_VOID
}

bool VM::opIn(Value needle, Value haystack) {
    CallFrame* frame = getCurrentFrame();
    bool found = false;

    if (needle.isString() && haystack.isString()) {
        found = haystack.asString().find(needle.asString()) != std::string::npos;
    } else if (haystack.isObjType(ObjType::LIST)) {
        const auto& L = static_cast<ObjList*>(haystack.asObj())->vec;
        for (const auto& e : L) {
            try {
                bool eq = (needle.isString() && e.isString()) ? (needle.asString() == e.asString()) : Value::equals(needle, e);
                if (eq) { found = true; break; }
            } catch (...) {}
        }
    } else if (haystack.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(haystack.asObj());
        found = d->keyMap.find(needle) != d->keyMap.end();
    } else if (haystack.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(haystack.asObj());
        if (needle.isString()) {
            found = ns->fields.find(needle.asString()) != ns->fields.end();
        }
    } else if (haystack.isClass()) {
        auto cls = static_cast<ObjClass*>(haystack.asObj());
        if (needle.isString()) {
            std::string key = needle.asString();
            ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
            if (ctxOwner) {
                auto it = ctxOwner->properties.find(key);
                if (it != ctxOwner->properties.end() && it->second.is_local) {
                    found = true;
                }
            }
            if (!found) {
                while (cls) {
                    auto it = cls->properties.find(key);
                    if (it != cls->properties.end() && !it->second.is_local) {
                        found = true;
                        break;
                    }
                    cls = cls->parent;
                }
            }
        } else if (needle.isInstance()) {
            // ★ 类/ trait 作为"类型"用时，实例的归属判定和 isinstance 同一套语义
            //   （trait 组合、祖先链都要算），否则 `B() in A` 与 `isinstance(B(), A)`
            //   会给出互相矛盾的答案。
            found = needle.asInstance()->classDef->conformsTo(cls);
        }
    } else if (haystack.isObjType(ObjType::SET)) {
        auto s = static_cast<ObjSet*>(haystack.asObj());
        found = s->keys.find(needle) != s->keys.end();
    } else if (haystack.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(haystack.asObj())->mat;
        if (needle.isNumber() || needle.isObjType(ObjType::BIGINT) || needle.isObjType(ObjType::FRACTION)) {
            double nv = needle.asFloat();
            for (int i = 0; i < m.getRows(); ++i) {
                for (int j = 0; j < m.getCols(); ++j) {
                    if (m(i, j) == nv) { found = true; break; }
                }
                if (found) break;
            }
        }
    } else if (haystack.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(haystack.asObj())->mat;
        if (needle.isNumber() || needle.isObjType(ObjType::BIGINT) || needle.isObjType(ObjType::FRACTION) || needle.isObjType(ObjType::COMPLEX)) {
            Complex nv = needle.asComplex();
            for (int i = 0; i < m.getRows(); ++i) {
                for (int j = 0; j < m.getCols(); ++j) {
                    if (m(i, j) == nv) { found = true; break; }
                }
                if (found) break;
            }
        }
    } else if (haystack.isObjType(ObjType::SYM_MATRIX)) {
        const auto& m = static_cast<ObjSymMatrix*>(haystack.asObj())->mat;
        if (needle.isSymbolic() || needle.isNumber() || needle.isBigInt() || needle.isObjType(ObjType::FRACTION) || needle.isComplex()) {
            SymExpr nv = needle.asSymbolic();
            for (int i = 0; i < m.getRows(); ++i) {
                for (int j = 0; j < m.getCols(); ++j) {
                    if (m(i, j) == nv) { found = true; break; }
                }
                if (found) break;
            }
        }
    } else if (haystack.isInstance()) {
        auto [method, owner] = findDunder(haystack, DUNDER_CONTAINS);
        if (method) {
            found = evaluateTruthiness(callDunder(haystack, method, owner, {needle}));
        } else {
            auto inst = haystack.asInstance();
            if (needle.isString()) {
                std::string key = needle.asString();
                ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                if (ctxOwner) {
                    if (inst->hasPrivate(ctxOwner, key)) found = true;
                }
                if (!found) {
                    if (inst->ownHas(key) && !inst->propFlags(key).is_local) found = true;

                }
                if (!found) {
                    auto cls = inst->classDef;
                    while (cls) {
                        auto cit = cls->properties.find(key);
                        if (cit != cls->properties.end() && !cit->second.is_local && !cit->second.is_static && cit->second.val.isFunctionClosure()) {
                            found = true;
                            break;
                        }
                        cls = cls->parent;
                    }
                    if (!found) {
                        auto [getattrMethod, getattrOwner] = findDunder(haystack, DUNDER_GETATTR);
                        if (getattrMethod) {
                            try {
                                callDunder(haystack, getattrMethod, getattrOwner, {needle});
                                found = true;
                            } catch (...) {
                                // Fall through to false
                            }
                        }
                    }
                }
            }
        }
    } else if (haystack.isType()) {
        found = checkValueType(needle, static_cast<ObjTypeDef*>(haystack.asObj()));  // 包含：needle 是类型的值
    } else {
        JC2_THROW(RuntimeError, "'in' requires a string, list, dict, set, matrix, or instance.");
    }

    return found;
}

Value VM::opMatchType(Value val, Value typeVal) {
    if (typeVal.isClass()) {
        ObjClass* expectedClass = static_cast<ObjClass*>(typeVal.asObj());
        bool matched = val.isInstance() && val.asInstance()->classDef->conformsTo(expectedClass);
        return Value(matched);
    } else {
        if (!typeVal.isType()) JC2_THROW(TypeError, "Expected a type object.");
        return Value(checkValueType(val, static_cast<ObjTypeDef*>(typeVal.asObj())));
    }
}

Value VM::opIsSubset(Value a, Value b) {
    // 1. dunder 重载：a.__subsets__(b)
    if (a.isInstance()) {
        auto [method, owner] = findDunder(a, DUNDER_SUBSET);
        if (method) {
            return callDunder(a, method, owner, {b});
        }
    }
    // 2. 类型子集（Class 自动提升为 typedef，集合子集 + ANY 特判 + class 子类）
    auto promoteToType = [](const Value& v) -> ObjTypeDef* {
        if (v.isType()) return static_cast<ObjTypeDef*>(v.asObj());
        if (v.isClass()) return internType({static_cast<ObjClass*>(v.asObj())});
        return nullptr;
    };
    ObjTypeDef* ta = promoteToType(a);
    ObjTypeDef* tb = promoteToType(b);
    if (ta && tb) {
        for (const auto& t : ta->types) {
            bool covered = false;
            for (const auto& u : tb->types) {
                if (std::holds_alternative<BuiltinType>(t) && std::holds_alternative<BuiltinType>(u)) {
                    BuiltinType bt = std::get<BuiltinType>(t);
                    BuiltinType bu = std::get<BuiltinType>(u);
                    if (bu == BuiltinType::ANY || bt == bu) { covered = true; break; }
                } else if (std::holds_alternative<ObjClass*>(t) && std::holds_alternative<ObjClass*>(u)) {
                    ObjClass* ca = std::get<ObjClass*>(t);
                    ObjClass* cb = std::get<ObjClass*>(u);
                    if (ca->conformsTo(cb)) { covered = true; break; }
                }
            }
            if (!covered) return Value(false);
        }
        return Value(true);
    }
    // 3. 集合子集
    if (a.isObjType(ObjType::SET) && b.isObjType(ObjType::SET)) {
        auto sa = static_cast<ObjSet*>(a.asObj());
        auto sb = static_cast<ObjSet*>(b.asObj());
        for (size_t _i = 0; _i < sa->storageSize(); ++_i) { if (!sa->isAlive(_i)) continue; const Value& k = sa->keyAt(_i);
            if (sb->keys.find(k) == sb->keys.end()) return Value(false);
        }
        return Value(true);
    }
    JC2_THROW(TypeError, "'<:' requires types, classes, sets, or an instance with __subsets__.");
}

bool VM::needsResumableLookup(const Value& container, const Value& key) const {
    if (container.isObjType(ObjType::SET)) {
        return lookupNeedsContinuation(LookupContainer::Set, container, key);
    }
    return lookupNeedsContinuation(LookupContainer::Dict, container, key);
}

// JIT 守卫谓词：判断容器操作是否需要交给解释器的可恢复查找。纯查询，无副作用。
uint64_t jc2_jit_lookup_needs(uint64_t container_bits, uint64_t key_bits) {
    VM* vm = VM::activeVM;
    if (!vm) return 0;
    Value container = Value::fromRawBits(container_bits);
    if (!container.isObjType(ObjType::DICT) && !container.isObjType(ObjType::SET)) return 0;
    return vm->needsResumableLookup(container, Value::fromRawBits(key_bits)) ? 1 : 0;
}

uint64_t jc2_jit_in(uint64_t b_bits, uint64_t c_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(b_bits) || jc2_jit_value_is_instance(c_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    bool found = vm->opIn(Value::fromRawBits(b_bits), Value::fromRawBits(c_bits));
    return Value(found).as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_import(uint64_t b_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value path = Value::fromRawBits(b_bits);
    if (!path.isString()) JC2_THROW(RuntimeError, "import requires a string path.");
    Value result = vm->importModule(path.asString());
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_match_type(uint64_t b_bits, uint64_t c_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value result = vm->opMatchType(Value::fromRawBits(b_bits), Value::fromRawBits(c_bits));
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_is_subset(uint64_t b_bits, uint64_t c_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(b_bits) || jc2_jit_value_is_instance(c_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value result = vm->opIsSubset(Value::fromRawBits(b_bits), Value::fromRawBits(c_bits));
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_index_get(uint64_t* values, uint32_t dims, uint32_t noThrow) {

    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(values[0])) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();

    Value obj = Value::fromRawBits(values[0]);
    std::vector<Value> args;
    args.reserve(dims);
    for (uint32_t i = 0; i < dims; ++i) {
        args.push_back(Value::fromRawBits(values[1 + i]));
    }

    Value result;

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        auto [getitemMethod, owner] = vm->findDunder(obj, "__getitem__");
        if (getitemMethod) {
            try {
                result = vm->callDunder(obj, getitemMethod, owner, args);
            } catch (...) {
                if (noThrow) result = Value::uninit();
                else throw;
            }
        } else if (dims == 1 && args[0].isString()) {
            std::string keyStr = args[0].asString();
            if (isReservedInternalName(keyStr)) {
                if (noThrow) result = Value::uninit();
                else errAccessPrivateDynamic();
            } else {
                ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                bool foundPrivate = false;
                if (ctxOwner) {
                    Value* pv = nullptr; PropFlags pdesc;
                    if (inst->ownStoragePrivate(ctxOwner, keyStr, pv, pdesc)) {
                        result = *pv;
                        foundPrivate = true;
                    }
                }
                if (!foundPrivate) {
                    const PropFlags pdesc = inst->propFlags(keyStr);
                    if (inst->ownHas(keyStr) && !inst->propFlags(keyStr).is_local) {result = *inst->ownGet(keyStr);}
 else {
                        if (noThrow) result = Value::uninit();
                        else JC2_THROW(RuntimeError, "Property '" + keyStr + "' not found.");
                    }
                }
            }
        } else {
            if (noThrow) result = Value::uninit();
            else JC2_THROW(TypeError, "Instance does not support this indexing. Implement __getitem__.");
        }
    } else if (dims == 1) {
        Value idx = args[0];
        if (obj.isObjType(ObjType::LIST)) {
            auto list = static_cast<ObjList*>(obj.asObj());
            auto range = idx.parseIndex(static_cast<int>(list->vec.size()), noThrow != 0);
            if (!range.isSlice && range.scalarIdx == -1) result = Value::uninit();
            else if (!range.isSlice) result = list->vec[range.scalarIdx];
            else {
                ObjList* resList = GcHeap::get().allocate<ObjList>();
                resList->vec.reserve(range.sliceInfo.count);
                for (int i = 0; i < range.sliceInfo.count; ++i) {
                    resList->vec.push_back(list->vec[range.sliceInfo.start + i * range.sliceInfo.step]);
                }
                result = Value(resList);
            }
        } else if (obj.isString()) {
            ObjString* objStr = obj.asObjString();
            auto range = idx.parseIndex(static_cast<int>(objStr->charLength), noThrow != 0);
            if (!range.isSlice && range.scalarIdx == -1) result = Value::uninit();
            else if (!range.isSlice) {
                if (objStr->isAscii) {
                    char c_str[2] = { objStr->str[range.scalarIdx], '\0' };
                    result = Value(c_str);
                } else {
                    result = Value(utf8::substring(objStr->str, range.scalarIdx, 1, objStr->isAscii));
                }
            } else {
                std::string resStr;
                if (objStr->isAscii) {
                    resStr.reserve(range.sliceInfo.count);
                    for (int i = 0; i < range.sliceInfo.count; ++i) {
                        resStr += objStr->str[range.sliceInfo.start + i * range.sliceInfo.step];
                    }
                } else {
                    for (int i = 0; i < range.sliceInfo.count; ++i) {
                        resStr += utf8::substring(objStr->str, range.sliceInfo.start + i * range.sliceInfo.step, 1, false);
                    }
                }
                result = Value(resStr);
            }
        } else if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
            auto processMatGet = [&](const auto& m) -> Value {
                using MatType = std::decay_t<decltype(m)>;
                int n = (m.getRows() == 1) ? m.getCols() : ((m.getCols() == 1) ? m.getRows() : m.getRows());
                auto range = idx.parseIndex(n, noThrow != 0);
                if (!range.isSlice && range.scalarIdx == -1) return Value::uninit();
                
                if (!range.isSlice) {
                    if (m.getRows() == 1) return Value(m(0, range.scalarIdx));
                    else if (m.getCols() == 1) return Value(m(range.scalarIdx, 0));
                    else {
                        using ElemType = std::decay_t<decltype(m(0,0))>;
                        std::vector<ElemType> row(m.getCols());
                        for (int j = 0; j < m.getCols(); ++j) row[j] = m(range.scalarIdx, j);
                        return Value(MatType(1, m.getCols(), row));
                    }
                } else {
                    // 切片：返回视图（Matrix<T> 零拷贝，SymMatrix 拷贝）
                    if (m.getRows() == 1) {
                        return Value(m.view(0, 1, 1, range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count));
                    } else if (m.getCols() == 1) {
                        return Value(m.view(range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count, 0, 1, 1));
                    } else {
                        return Value(m.view(range.sliceInfo.start, range.sliceInfo.step, range.sliceInfo.count, 0, 1, m.getCols()));
                    }
                }
            };
            if (obj.isObjType(ObjType::REAL_MATRIX)) result = processMatGet(static_cast<ObjRealMatrix*>(obj.asObj())->mat);
            else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) result = processMatGet(static_cast<ObjComplexMatrix*>(obj.asObj())->mat);
            else result = processMatGet(static_cast<ObjSymMatrix*>(obj.asObj())->mat);
        } else if (obj.isObjType(ObjType::DICT)) {
            if (idx.isSlice()) JC2_THROW(TypeError, "Dict does not support slice indexing.");
            auto dict = static_cast<ObjDict*>(obj.asObj());
            auto it = dict->keyMap.find(idx);
            if (it == dict->keyMap.end()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Key '" + idx.toRepr() + "' not found.");
            } else {
                result = dict->values[it->second];
            }
        } else if (obj.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(obj.asObj());
            if (!idx.isString()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Namespace keys must be strings.");
            } else {
                std::string key = idx.asString();
                auto it = ns->fields.find(key);
                if (it == ns->fields.end()) {
                    if (noThrow) result = Value::uninit();
                    else JC2_THROW(RuntimeError, "Key '" + key + "' not found in namespace.");
                } else {
                    result = *(it->second.upval->location);
                }
            }
        } else if (obj.isClass()) {
            auto cls = static_cast<ObjClass*>(obj.asObj());
            if (!idx.isString()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Class static field keys must be strings.");
            } else {
                std::string key = idx.asString();
                if (isReservedInternalName(key)) {
                    if (noThrow) result = Value::uninit();
                    else errAccessPrivateDynamic();
                } else {
                    bool foundStatic = false;
                    ObjClass* ctxOwner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
                    if (ctxOwner) {
                        const PropertyDescriptor* pd = ctxOwner->ownPrivate(key);
                        if (pd) {
                            if (pd->val.isFunctionClosure()) {
                                auto rawMethod = pd->val.asFunction();
                                result = Value(rawMethod);
                            } else {
                                result = pd->val;
                            }
                            foundStatic = true;
                        }
                    }
                    if (!foundStatic) {
                        auto c_cls = cls;
                        while (c_cls) {
                            auto it = c_cls->properties.find(key);
                            if (it != c_cls->properties.end() && !it->second.is_local) {
                                if (it->second.val.isFunctionClosure()) {
                                    auto rawMethod = it->second.val.asFunction();
                                    result = Value(rawMethod);
                                } else {
                                    result = it->second.val;
                                }
                                foundStatic = true;
                                break;
                            }
                            c_cls = c_cls->parent;
                        }
                    }
                    if (!foundStatic) {
                        if (noThrow) result = Value::uninit();
                        else JC2_THROW(RuntimeError, "Static field '" + key + "' not found in class.");
                    }
                }
            }
        } else if (obj.isSlice()) {
            if (!idx.isString()) {
                if (noThrow) result = Value::uninit();
                else JC2_THROW(RuntimeError, "Slice properties must be accessed with string keys.");
            } else {
                Value prop = obj.asSlice()->getProperty(idx.asString());
                if (prop.isUninit()) {
                    if (noThrow) result = Value::uninit();
                    else JC2_THROW(RuntimeError, "Property '" + idx.asString() + "' not found on slice.");
                } else {
                    result = prop;
                }
            }
        } else {
            if (noThrow) result = Value::uninit();
            else JC2_THROW(RuntimeError, "Unsupported 1D index get.");
        }
    } else if (dims == 2) {
        Value rowIdx = args[0];
        Value colIdx = args[1];
        if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
            auto processMatGet2D = [&](const auto& m) -> Value {
                auto rRange = rowIdx.parseIndex(m.getRows(), noThrow != 0);
                auto cRange = colIdx.parseIndex(m.getCols(), noThrow != 0);
                
                if ((!rRange.isSlice && rRange.scalarIdx == -1) || (!cRange.isSlice && cRange.scalarIdx == -1)) return Value::uninit();
                
                if (!rRange.isSlice && !cRange.isSlice) {
                    return Value(m(rRange.scalarIdx, cRange.scalarIdx));
                } else if (!rRange.isSlice && cRange.isSlice) {
                    return Value(m.view(rRange.scalarIdx, 1, 1, cRange.sliceInfo.start, cRange.sliceInfo.step, cRange.sliceInfo.count));
                } else if (rRange.isSlice && !cRange.isSlice) {
                    return Value(m.view(rRange.sliceInfo.start, rRange.sliceInfo.step, rRange.sliceInfo.count, cRange.scalarIdx, 1, 1));
                } else {
                    return Value(m.view(rRange.sliceInfo.start, rRange.sliceInfo.step, rRange.sliceInfo.count, cRange.sliceInfo.start, cRange.sliceInfo.step, cRange.sliceInfo.count));
                }
            };
            if (obj.isObjType(ObjType::REAL_MATRIX)) result = processMatGet2D(static_cast<ObjRealMatrix*>(obj.asObj())->mat);
            else if (obj.isObjType(ObjType::COMPLEX_MATRIX)) result = processMatGet2D(static_cast<ObjComplexMatrix*>(obj.asObj())->mat);
            else result = processMatGet2D(static_cast<ObjSymMatrix*>(obj.asObj())->mat);
        } else {
            if (noThrow) result = Value::uninit();
            else JC2_THROW(RuntimeError, "Unsupported 2D index get.");
        }
    } else {
        JC2_THROW(RuntimeError, "Unsupported index dimensionality.");
    }

    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

// 核心索引赋值：对 obj 做 args[i] = val。原地改（引用类型）或 COW（矩阵，更新 obj 引用）。
// 不写寄存器，返回结果 obj（原地或 COW 新对象）。
static Value vmIndexSetCore(VM* vm, Value obj, std::vector<Value>& args, Value val) {
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        auto [setitemMethod, owner] = vm->findDunder(obj, "__setitem__");
        if (setitemMethod) {
            args.push_back(val);
            vm->callDunder(obj, setitemMethod, owner, args);
        } else if (args.size() == 1 && args[0].isString()) {
            std::string keyStr = args[0].asString();
            if (isReservedInternalName(keyStr)) {
                errAccessPrivateDynamic();
            }
            ObjClass* ctxOwner = vm->getCurrentFrame()->classContext.isClass() ? static_cast<ObjClass*>(vm->getCurrentFrame()->classContext.asObj()) : nullptr;
            bool foundPrivate = false;
            if (ctxOwner) {
                Value* pv = nullptr; PropFlags pdesc;
                if (inst->ownStoragePrivate(ctxOwner, keyStr, pv, pdesc)) {
                    if (pdesc.is_const) JC2_THROW(RuntimeError, "Cannot modify const private property '" + keyStr + "'.");
                    vm->invalidateJITOnContainerReplace(*pv, val);
                    *pv = val;
                    foundPrivate = true;
                }
            }
            if (!foundPrivate) {
                Value oldVal = Value::none();
                const PropFlags pdesc = inst->propFlags(keyStr);
                if (inst->ownHas(keyStr)) {oldVal = *inst->ownGet(keyStr);}

                vm->invalidateJITOnContainerReplace(oldVal, val);
                inst->setProperty(keyStr, val);
            }
        } else {
            JC2_THROW(TypeError, "Instance does not support this indexing. Implement __setitem__.");
        }
    } else if (args.size() == 1) {
        Value idx = args[0];
        if (obj.isObjType(ObjType::LIST)) {
            auto list = static_cast<ObjList*>(obj.asObj());
            auto range = idx.parseIndex(static_cast<int>(list->vec.size()), false);
            if (!range.isSlice) {
                vm->invalidateJITOnContainerReplace(list->vec[range.scalarIdx], val);
                list->mut()[range.scalarIdx] = val;
            } else {
                if (val.isObjType(ObjType::LIST)) {
                    const auto& srcL = static_cast<ObjList*>(val.asObj())->vec;
                    if (static_cast<int>(srcL.size()) != range.sliceInfo.count) JC2_THROW(RuntimeError, "Slice assignment size mismatch.");
                    for (int k = 0; k < range.sliceInfo.count; ++k) list->mut()[range.sliceInfo.start + k * range.sliceInfo.step] = srcL[k];
                } else {
                    for (int i = 0; i < range.sliceInfo.count; ++i) list->mut()[range.sliceInfo.start + i * range.sliceInfo.step] = val;
                }
            }
        } else if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
            errMatImmutableSetItem();
        } else if (obj.isObjType(ObjType::DICT)) {
            if (idx.isSlice()) JC2_THROW(TypeError, "Dict does not support slice indexing.");
            auto dict = static_cast<ObjDict*>(obj.asObj());
            Value oldVal = Value::none();
            auto dit = dict->keyMap.find(idx);
            if (dit != dict->keyMap.end()) oldVal = dict->values[dit->second];
            vm->invalidateJITOnContainerReplace(oldVal, val);
            dict->set(idx, val);
        } else if (obj.isObjType(ObjType::NAMESPACE)) {
            auto ns = static_cast<ObjNamespace*>(obj.asObj());
            if (!idx.isString()) JC2_THROW(RuntimeError, "Namespace keys must be strings.");
            std::string key = idx.asString();
            Value oldVal = Value::none();
            auto nsIt = ns->fields.find(key);
            if (nsIt != ns->fields.end()) oldVal = *(nsIt->second.upval->location);
            vm->invalidateJITOnContainerReplace(oldVal, val);
            ns->setField(key, val);
        } else if (obj.isClass()) {
            auto cls = static_cast<ObjClass*>(obj.asObj());
            if (!idx.isString()) JC2_THROW(RuntimeError, "Class static field keys must be strings.");
            std::string key = idx.asString();
            if (isReservedInternalName(key)) {
                errAccessPrivateDynamic();
            }
            
            bool found = false;
            ObjClass* ctxOwner = vm->getCurrentFrame()->classContext.isClass() ? static_cast<ObjClass*>(vm->getCurrentFrame()->classContext.asObj()) : nullptr;
            if (ctxOwner) {
                PropertyDescriptor* pd = ctxOwner->ownPrivateMut(key);
                if (pd) {
                    if (pd->is_const) JC2_THROW(RuntimeError, "Cannot modify const private static property '" + key + "'.");
                    vm->invalidateJITOnContainerReplace(pd->val, val);
                    pd->val = val;
                    found = true;
                }
            }
            if (!found) {
                auto c_cls = cls;
                while (c_cls) {
                    auto it = c_cls->properties.find(key);
                    if (it != c_cls->properties.end() && it->second.is_field_decl) {
                        // 字段声明不是类成员：类上的赋值照旧新建一个 static（§2.6）
                        c_cls = c_cls->parent;
                        continue;
                    }
                    if (it != c_cls->properties.end()) {
                        // ★ 类定义完成后模板冻结（§2.8）
                        if (!it->second.is_static) JC2_THROW(RuntimeError, "Cannot modify frozen method template '" + key + "'.");
                        if (it->second.is_local) {
                            if (c_cls == cls) JC2_THROW(RuntimeError, "Cannot modify private static property '" + key + "'.");
                            break;
                        }
                        if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot modify const static property '" + key + "'.");
                        vm->invalidateJITOnContainerReplace(it->second.val, val);
                        it->second.val = val;
                        found = true;
                        break;
                    }
                    c_cls = c_cls->parent;
                }
            }
            if (!found) {
                vm->invalidateJITOnContainerReplace(Value::none(), val);
                if (cls) cls->properties[key] = { val, false, false, false, true };
            }
        } else {
            JC2_THROW(RuntimeError, "Unsupported 1D index set.");
        }
    } else if (args.size() == 2) {
        Value rowIdx = args[0];
        Value colIdx = args[1];
        if (obj.isObjType(ObjType::REAL_MATRIX) || obj.isObjType(ObjType::COMPLEX_MATRIX) || obj.isObjType(ObjType::SYM_MATRIX)) {
            errMatImmutableSetElement();
        } else {
            JC2_THROW(RuntimeError, "Unsupported 2D index set.");
        }
    } else {
        JC2_THROW(RuntimeError, "Unsupported index dimensionality.");
    }
    
    return obj;
}

uint64_t jc2_jit_index_set(uint64_t* values, uint32_t dims, uint32_t objReg) {

    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(values[0])) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value obj = Value::fromRawBits(values[0]);
    Value val = Value::fromRawBits(values[dims + 1]);
    std::vector<Value> args;
    args.reserve(dims);
    for (uint32_t i = 0; i < dims; ++i) {
        args.push_back(Value::fromRawBits(values[1 + i]));
    }
    Value result = vmIndexSetCore(vm, obj, args, val);
    CallFrame* frame = vm->getCurrentFrame();
    vm->getRegisters()[frame->registerBase + objReg] = result;
    vm->getCurrentFrame()->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_truthy(uint64_t val_bits) {
    Value val = Value::fromRawBits(val_bits);
    if (jc2_jit_value_is_instance(val_bits)) return jc2_jit_deopt_to_interpreter();
    return VM::activeVM->evaluateTruthiness(val) ? 1 : 0;
}

uint64_t jc2_jit_invoke(uint64_t* values, const JitInvokeInfo* info) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value* regs = vm->getRegisters();
    int base = vm->getCurrentFrame()->registerBase;
    int initialFrameCount = vm->frameCount;
    
    uint32_t total = info->argc + 1 + (info->fbType == 1 ? 1 : 0);
    for (uint32_t i = 0; i < total; ++i) {
        regs[base + info->objReg + i] = Value::fromRawBits(values[i]);
    }
    
    vm->execInvoke(info->objReg, info->argc, 0, info->icIdx, false, static_cast<int>(info->fbType), info->isPrivate != 0);
    {
        // 这次调用被登记为“产生操作”：JIT 无法驱动操作帧，撤销它并请求去优化，
        // 由解释器在同一字节码位置重新执行该 INVOKE。
        CallFrame* cf = vm->getCurrentFrame();
        if (cf && cf->operation) {
            cf->operation.reset();
            cf->operationResult.reset();
            jit::g_jit_operation_deopt = 1;
            return 0;
        }
    }
    
    if (vm->frameCount > initialFrameCount) {
        int targetDepth = initialFrameCount;
        Value res = vm->run(targetDepth);
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    } else {
        Value res = regs[base + info->objReg];
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    }
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_super_invoke(uint64_t* values, const JitSuperInvokeInfo* info) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value* regs = vm->getRegisters();
    int base = vm->getCurrentFrame()->registerBase;
    int initialFrameCount = vm->frameCount;
    
    uint32_t total = info->argc + 1;
    for (uint32_t i = 0; i < total; ++i) {
        regs[base + info->objReg + i] = Value::fromRawBits(values[i]);
    }
    
    vm->execSuperInvoke(info->objReg, info->argc, 0, info->nameIdx, false);
    
    if (vm->frameCount > initialFrameCount) {
        int targetDepth = initialFrameCount;
        Value res = vm->run(targetDepth);
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    } else {
        Value res = regs[base + info->objReg];
        vm->getCurrentFrame()->jitReturnSlot = res;
        return res.as_bits;
    }
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_self() {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value selfCtx = vm->getCurrentFrame()->selfContext;
    if (selfCtx.isNone()) JC2_THROW(RuntimeError, "'self' accessed outside of context.");
    vm->getCurrentFrame()->jitReturnSlot = selfCtx;
    return selfCtx.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_current_closure() {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value closure(vm->getCurrentFrame()->closure);
    vm->getCurrentFrame()->jitReturnSlot = closure;
    return closure.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_get_upval(uint32_t uvIdx) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (!frame->closure || uvIdx >= static_cast<uint32_t>(frame->closure->upvalueCount))
        JC2_THROW(InternalError, "Invalid upvalue index.");
    Value res = vm->readUpvalue(frame->closure->upvalues[uvIdx]);
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_upval(uint32_t uvIdx, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    if (!frame->closure || uvIdx >= static_cast<uint32_t>(frame->closure->upvalueCount))
        JC2_THROW(InternalError, "Invalid upvalue index.");
    vm->writeUpvalue(frame->closure->upvalues[uvIdx], Value::fromRawBits(val_bits));
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_super(uint64_t obj_bits, uint32_t nameIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    
    const std::string& field = chunk->constants[nameIdx].asString();
    Value selfVal = Value::fromRawBits(obj_bits);
    if (!selfVal.isInstance()) errSuperInstanceContext();
    
    Value classVal = frame->classContext;
    if (!classVal.isClass()) errSuperClassContext();
    auto currentClass = static_cast<ObjClass*>(classVal.asObj());
    auto parentClass = currentClass->parent;
    if (!parentClass) errNoParentClass();
    
    ObjClosure* rawMethod = nullptr;
    ObjClass* ownerClass = nullptr;
    auto cls = parentClass;
    while (cls) {
        auto it = cls->properties.find(field);
        if (it != cls->properties.end() && !it->second.is_local && it->second.val.isFunctionClosure()) {
            rawMethod = it->second.val.asFunction();
            ownerClass = cls;
            break;
        }
        cls = cls->parent;
    }
    if (!rawMethod) JC2_THROW(RuntimeError, "Parent class has no method '" + field + "'.");
    
    (void)ownerClass;
    Value res(rawMethod);
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_prop(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(obj_bits)) { jit::g_jit_operation_deopt = 1; return; }
    VM* vm = VM::activeVM;
    
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    
    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        std::string keyStr = keyVal.asString();
        
        auto [setattrMethod, owner] = vm->findDunder(obj, DUNDER_SETATTR);
        if (setattrMethod) {
            inst->checkModify();
            const PropFlags pdesc = inst->propFlags(keyStr);
            if (inst->ownHas(keyStr)) {if (pdesc.is_local) errModifyPrivateProp(keyStr);
                if (pdesc.is_const) errModifyConstProp(keyStr);}

            vm->callDunder(obj, setattrMethod, owner, {keyVal, val});
        } else {
            Value oldVal = Value::none();
            const PropFlags pdesc = inst->propFlags(keyStr);
            if (inst->ownHas(keyStr)) {oldVal = *inst->ownGet(keyStr);}

            vm->invalidateJITOnContainerReplace(oldVal, val);
            inst->setProperty(keyStr, val);
        }
    } else if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        if (ic.cachedBuiltinType == BuiltinType::DICT && ic.cachedFieldIndex != -1 && ic.cachedFieldIndex < static_cast<int>(d->storageSize()) && d->isAlive(static_cast<size_t>(ic.cachedFieldIndex))) {
            if (d->keyAt(ic.cachedFieldIndex).as_bits == keyVal.as_bits) {
                vm->invalidateJITOnContainerReplace(d->values[ic.cachedFieldIndex], val);
                d->values[ic.cachedFieldIndex] = val;
                return;
            }
        }
        auto it = d->keyMap.find(keyVal);
        if (it != d->keyMap.end()) {
            vm->invalidateJITOnContainerReplace(d->values[it->second], val);
            d->values[it->second] = val;
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(it->second);
        } else {
            vm->invalidateJITOnContainerReplace(Value::none(), val);
            ic.cachedBuiltinType = BuiltinType::DICT;
            ic.cachedFieldIndex = static_cast<int>(d->storageSize());
            d->set(keyVal, val);
        }
    } else if (obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        Value oldVal = Value::none();
        auto nsIt = ns->fields.find(keyVal.asString());
        if (nsIt != ns->fields.end()) oldVal = *(nsIt->second.upval->location);
        vm->invalidateJITOnContainerReplace(oldVal, val);
        ns->setField(keyVal.asString(), val);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        std::string keyStr = keyVal.asString();
        
        bool found = false;
        auto c_cls = cls;
        while (c_cls) {
            auto it = c_cls->properties.find(keyStr);
            if (it != c_cls->properties.end() && it->second.is_field_decl) {
                // 字段声明不是类成员：类上的赋值照旧新建一个 static（§2.6）
                c_cls = c_cls->parent;
                continue;
            }
            if (it != c_cls->properties.end()) {
                // ★ 类定义完成后模板冻结（§2.8）
                if (!it->second.is_static) JC2_THROW(RuntimeError, "Cannot modify frozen method template '" + keyStr + "'.");
                if (it->second.is_local) {
                    if (c_cls == cls) JC2_THROW(RuntimeError, "Cannot modify private static property '" + keyStr + "'.");
                    break;
                }
                if (it->second.is_const) JC2_THROW(RuntimeError, "Cannot modify const static property '" + keyStr + "'.");
                vm->invalidateJITOnContainerReplace(it->second.val, val);
                it->second.val = val;
                found = true;
                break;
            }
            c_cls = c_cls->parent;
        }
        if (!found) {
            vm->invalidateJITOnContainerReplace(Value::none(), val);
            if (cls && val.isFunctionClosure() && !val.asFunction()->owner_class) val.asFunction()->owner_class = cls;
            if (cls) cls->properties[keyStr] = { val, false, false, false, true };
        }
    } else {
        JC2_THROW(RuntimeError, "Cannot set property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_dict_rest(uint64_t obj_bits, uint64_t exclude_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value obj = Value::fromRawBits(obj_bits);
    Value excludeKeysVal = Value::fromRawBits(exclude_bits);
    
    std::unordered_set<std::string> excludeKeys;
    if (excludeKeysVal.isObjType(ObjType::LIST)) {
        for (const auto& k : static_cast<ObjList*>(excludeKeysVal.asObj())->vec) {
            if (k.isString()) excludeKeys.insert(k.asString());
        }
    }
    
    ObjDict* restDict = GcHeap::get().allocate<ObjDict>();
    Value res(restDict);
    GcValueGuard guard(res);
    
    if (obj.isObjType(ObjType::DICT)) {
        auto d = static_cast<ObjDict*>(obj.asObj());
        for (size_t _i = 0; _i < d->storageSize(); ++_i) { if (!d->isAlive(_i)) continue; const Value& k = d->keyAt(_i); const Value& v = d->values[_i];
            if (k.isString() && excludeKeys.count(k.asString())) continue;
            restDict->set(k, v);
        }
    } else if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
        if (prop.is_local) return;
        if (isReservedInternalName(k)) return;
        if (excludeKeys.count(k)) return;
        restDict->set(Value(k), prop.val);
    });
    } else if (obj.isObjType(ObjType::NAMESPACE)) {
        auto ns = static_cast<ObjNamespace*>(obj.asObj());
        for (const auto& [k, field] : ns->fields) {
            if (excludeKeys.count(k)) continue;
            restDict->set(Value(k), *(field.upval->location));
        }
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        while (cls) {
            for (const auto& [k, prop] : cls->properties) {
                if (prop.is_local) continue;
                if (isReservedInternalName(k)) continue;
                if (excludeKeys.count(k)) continue;
                if (restDict->keyMap.find(Value(k)) == restDict->keyMap.end()) {
                    restDict->set(Value(k), prop.val);
                }
            }
            cls = cls->parent;
        }
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_assign_global(uint32_t slot, uint64_t src_bits) {
    JIT_CALLOUT_TRY
    Value src = Value::fromRawBits(src_bits);
    VM::activeVM->setGlobalSlot(slot, src);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_arith_add(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_ADD); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RADD); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs + rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_sub(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_SUB); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RSUB); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs - rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_mul(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_MUL); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RMUL); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs * rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_div(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_DIV); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RDIV); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs / rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_idiv(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_IDIV); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RIDIV); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = idivide(lhs, rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_mod(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_MOD); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RMOD); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs % rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_pow(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_POW); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RPOW); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs ^ rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_arith_ldiv(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    if (jc2_jit_value_is_instance(lhs_bits) || jc2_jit_value_is_instance(rhs_bits)) return jc2_jit_deopt_to_interpreter();
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_LDIV); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RLDIV); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = ldivide(lhs, rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_and(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_BITAND); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RBITAND); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs & rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_or(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_BITOR); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RBITOR); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs | rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_xor(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_BITXOR); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RBITXOR); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = bitXor(lhs, rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_shl(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_LSHIFT); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RLSHIFT); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs << rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_bitwise_shr(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, DUNDER_RSHIFT); if (meth) { res = vm->callDunder(lhs, meth, owner, {rhs}); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, DUNDER_RRSHIFT); if (meth) { res = vm->callDunder(rhs, meth, owner, {lhs}); goto done; } }
    res = lhs >> rhs;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_unary_unm(uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(val_bits);
    Value res;
    if (val.isInstance()) { auto [meth, owner] = vm->findDunder(val, DUNDER_NEG); if (meth) { res = vm->callDunder(val, meth, owner, {}); goto done; } }
    res = -val;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_unary_bnot(uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(val_bits);
    Value res;
    if (val.isInstance()) { auto [meth, owner] = vm->findDunder(val, DUNDER_BITNOT); if (meth) { res = vm->callDunder(val, meth, owner, {}); goto done; } }
    res = ~val;
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

// ★ 三向比较的返回值校验：必须是实数（bool 不算），NaN 视为非法。
int VM::compareResultSign(const Value& r, const std::string& who) {
    if (r.isBool() || !(r.isNumber() || r.isBigInt() || r.isObjType(ObjType::FRACTION)) || std::isnan(r.asFloat())) {
        JC2_THROW(TypeError, who + " must return a real number (-1, 0 or 1).");
    }
    double d = r.asFloat();
    return d < 0 ? -1 : (d > 0 ? 1 : 0);
}

bool VM::hasCmpProtocol(const Value& v) {
    return v.isInstance() && (findDunder(v, DUNDER_CMP).first || findDunder(v, DUNDER_RCMP).first);
}

// ★ 边界：本函数同步执行实例的 __cmp__/__rcmp__/__lt__。调用方必须先调度脚本 dunder
//   （OrderOp/CompareOp 已如此；JIT callout 对实例直接请求去优化）。这里只应接到原生
//   dunder 或非实例值，原生 dunder 的返回值按标量处理。
int VM::compareValues(const Value& a, const Value& b) {
    if (a.isInstance()) {
        auto [m, owner] = findDunder(a, DUNDER_CMP);
        if (m) return compareResultSign(callDunder(a, m, owner, { b }), DUNDER_CMP);
    }
    if (b.isInstance()) {
        auto [m, owner] = findDunder(b, DUNDER_RCMP);
        if (m) return compareResultSign(callDunder(b, m, owner, { a }), DUNDER_RCMP);
        auto [m2, o2] = findDunder(b, DUNDER_CMP);
        if (m2) return -compareResultSign(callDunder(b, m2, o2, { a }), DUNDER_CMP);
    }
    // __lt__ / __eq__ 组合提供自然序。sort / min / max / <=> 使用同一入口。
    bool hasLt = false;
    bool lessAB = false;
    bool lessBA = false;
    if (a.isInstance()) {
        auto [m, owner] = findDunder(a, DUNDER_LT);
        if (m) {
            hasLt = true;
            lessAB = evaluateTruthiness(callDunder(a, m, owner, { b }));
        }
    }
    if (b.isInstance()) {
        auto [m, owner] = findDunder(b, DUNDER_LT);
        if (m) {
            hasLt = true;
            lessBA = evaluateTruthiness(callDunder(b, m, owner, { a }));
        }
    }
    if (hasLt) {
        if (lessAB) return -1;
        if (lessBA) return 1;
        if (Value::equals(a, b)) return 0;
        JC2_THROW(TypeError, "Values are not totally ordered with __lt__/__eq__: " + a.typeName() + " and " + b.typeName() + ".");
    }
    auto orderable = [](const Value& v) {
        return v.isNumber() || v.isBigInt() || v.isObjType(ObjType::FRACTION) || v.isString();
    };
    if (!orderable(a) || !orderable(b) || a.isString() != b.isString()) {
        JC2_THROW(TypeError, "Values are not orderable with '<=>': " + a.typeName() + " and " + b.typeName() + ".");
    }
    if (Value::equals(a, b)) return 0;
    if (a < b) return -1;
    if (b < a) return 1;
    JC2_THROW(TypeError, "Values are not orderable with '<=>': " + a.typeName() + " and " + b.typeName() + ".");
}

uint64_t jc2_jit_cmp(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res = Value(vm->compareValues(lhs, rhs));
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_eq(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__eq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__eq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
    res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) == 0) : Value(Value::equals(lhs, rhs));
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_neq(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__neq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__eq__"); if (meth) { res = Value(!vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__neq__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__eq__"); if (meth) { res = Value(!vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
    res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) != 0) : Value(!Value::equals(lhs, rhs));
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_lt(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { auto [meth, owner] = vm->findDunder(lhs, "__lt__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; } }
    if (rhs.isInstance()) { auto [meth, owner] = vm->findDunder(rhs, "__gt__"); if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; } }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) < 0) : Value(lhs < rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_le(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(lhs, "__le__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; }
        auto [methLt, ownerLt] = vm->findDunder(lhs, "__lt__");
        if (methLt) {
            if (vm->evaluateTruthiness(vm->callDunder(lhs, methLt, ownerLt, {rhs}))) { res = Value(true); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(lhs, "__eq__");
            if (methEq) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, methEq, ownerEq, {rhs}))); goto done; }
        }
    }
    if (rhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(rhs, "__ge__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; }
        auto [methGt, ownerGt] = vm->findDunder(rhs, "__gt__");
        if (methGt) {
            if (vm->evaluateTruthiness(vm->callDunder(rhs, methGt, ownerGt, {lhs}))) { res = Value(true); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(rhs, "__eq__");
            if (methEq) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, methEq, ownerEq, {lhs}))); goto done; }
        }
    }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) <= 0) : Value(lhs <= rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_gt(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(lhs, "__gt__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; }
        auto [methLt, ownerLt] = vm->findDunder(lhs, "__lt__");
        if (methLt) {
            if (vm->evaluateTruthiness(vm->callDunder(lhs, methLt, ownerLt, {rhs}))) { res = Value(false); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(lhs, "__eq__");
            if (methEq) { res = Value(!vm->evaluateTruthiness(vm->callDunder(lhs, methEq, ownerEq, {rhs}))); goto done; }
        }
    }
    if (rhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(rhs, "__lt__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; }
        auto [methGt, ownerGt] = vm->findDunder(rhs, "__gt__");
        if (methGt) {
            if (vm->evaluateTruthiness(vm->callDunder(rhs, methGt, ownerGt, {lhs}))) { res = Value(false); goto done; }
            auto [methEq, ownerEq] = vm->findDunder(rhs, "__eq__");
            if (methEq) { res = Value(!vm->evaluateTruthiness(vm->callDunder(rhs, methEq, ownerEq, {lhs}))); goto done; }
        }
    }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) > 0) : Value(lhs > rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_cmp_ge(uint64_t lhs_bits, uint64_t rhs_bits) {
    JIT_CALLOUT_TRY
    // ★ 实例比较会走脚本 dunder（__eq__/__lt__/__cmp__），JIT 不能同步执行：
    //   请求去优化，交解释器重放这条比较指令。
    if (Value::fromRawBits(lhs_bits).isInstance() || Value::fromRawBits(rhs_bits).isInstance()) {
        jit::g_jit_operation_deopt = 1;
        return 0;
    }
    VM* vm = VM::activeVM;
    Value lhs = Value::fromRawBits(lhs_bits);
    Value rhs = Value::fromRawBits(rhs_bits);
    Value res;
    if (lhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(lhs, "__ge__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(lhs, meth, owner, {rhs}))); goto done; }
        auto [methLt, ownerLt] = vm->findDunder(lhs, "__lt__");
        if (methLt) { res = Value(!vm->evaluateTruthiness(vm->callDunder(lhs, methLt, ownerLt, {rhs}))); goto done; }
    }
    if (rhs.isInstance()) { 
        auto [meth, owner] = vm->findDunder(rhs, "__le__");
        if (meth) { res = Value(vm->evaluateTruthiness(vm->callDunder(rhs, meth, owner, {lhs}))); goto done; }
        auto [methGt, ownerGt] = vm->findDunder(rhs, "__gt__");
        if (methGt) { res = Value(!vm->evaluateTruthiness(vm->callDunder(rhs, methGt, ownerGt, {lhs}))); goto done; }
    }
        res = (vm->hasCmpProtocol(lhs) || vm->hasCmpProtocol(rhs)) ? Value(vm->compareValues(lhs, rhs) >= 0) : Value(lhs >= rhs);
done:
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

// ★ jc2_jit_closure 走「变参 callout」约定：首形参 values 是 CodeEmitter 压栈的值
//   数组（只在 numValues > 0 时走这条约定，真正的实参改走 rdx/r8）。少了这个形参，
//   rcx 会被当成 fnIdx —— 任何"捕获了局部变量"的闭包在 JIT 下都会以
//   InternalError: Invalid function index 崩掉。
//   values[] 的布局（与 BytecodeToHIR 的 CLOSURE 严格对应）：
//     [0 .. P-1] 参数类型；[P] 返回类型；[P+1 ..] 捕获的局部 upvalue（保活用）。
//   参数类型与返回类型必须从这里取，不能按寄存器号回读帧槽 —— 现代 JIT callout
//   不做全量写回，HIR 局部值不会落到帧槽上。
uint64_t jc2_jit_closure(uint64_t* values, uint32_t fnIdx, uint32_t registerOffset) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    Value* regs = vm->getRegisters();
    int base = frame->registerBase;
    
    if (fnIdx >= vm->getCompiledFunctions().size())
        JC2_THROW(InternalError, "Invalid function index.");
    auto& fn = vm->getCompiledFunctions()[fnIdx];
    // values[] 布局：先每个参数的类型（P 个），再返回类型，之后是 isLocal upvalue 的保活值
    const int paramTypeCount = static_cast<int>(fn->paramTypeRegs.size());
    auto closure = GcHeap::get().allocate<ObjClosure>(
        std::vector<std::string>{}, std::vector<bool>{}, fn->name, nullptr
    );
    Value res(closure);
    GcValueGuard closureGuard(res);
    closure->compiledFnIndex = fnIdx;

    if (!fn->upvalues.empty()) {
        // values[] 里各 isLocal upvalue 的值下标（按 fn->upvalues 顺序），
        // 与 BytecodeToHIR 的 CLOSURE 里那个保活循环严格对应。
        std::vector<int> localValIdx(fn->upvalues.size(), -1);
        {
            int k = paramTypeCount + 1;
            for (size_t i = 0; i < fn->upvalues.size(); ++i) {
                if (fn->upvalues[i].isLocal) localValIdx[i] = k++;
            }
        }
        closure->upvalueCount = static_cast<int>(fn->upvalues.size());
        closure->upvalues = new ObjUpVal*[closure->upvalueCount];
        for (int i = 0; i < closure->upvalueCount; ++i) closure->upvalues[i] = nullptr;
        for (int i = 0; i < closure->upvalueCount; ++i) {
            auto& uv = fn->upvalues[i];
            if (uv.isRef) {
                if (uv.isLocal) {
                    if (uv.isRefParam) {
                        closure->upvalues[i] = static_cast<ObjUpVal*>(regs[frame->refParamsBase + uv.index].asObj());
                    } else {
                        closure->upvalues[i] = vm->captureUpvaluePublic(base + registerOffset + uv.index);
                    }
                } else {
                    if (frame->closure && uv.index < frame->closure->upvalueCount)
                        closure->upvalues[i] = frame->closure->upvalues[uv.index];
                    else {
                        auto dummy = GcHeap::get().allocate<ObjUpVal>();
                        dummy->closed = Value::none();
                        dummy->location = &dummy->closed;
                        closure->upvalues[i] = dummy;
                    }
                }
            } else {
                auto dummy = GcHeap::get().allocate<ObjUpVal>();
                if (uv.isExplicitState) {
                    dummy->closed = Value::uninit();
                } else if (uv.isLocal) {
                    if (uv.isRefParam) {
                        dummy->closed = vm->readUpvalue(static_cast<ObjUpVal*>(regs[frame->refParamsBase + uv.index].asObj()));
                    } else {
                        // ★ 从 values[] 取，不能回读帧槽：现代 JIT callout 不做全量写回，
                        //   HIR 局部值不会落到帧槽上，回读拿到的是旧值（捕获到 none）。
                        dummy->closed = Value::fromRawBits(values[localValIdx[i]]);
                    }
                } else {
                    if (frame->closure && uv.index < frame->closure->upvalueCount) {
                        dummy->closed = vm->readUpvalue(frame->closure->upvalues[uv.index]);
                    } else if (uv.isGlobal) {
                        dummy->closed = vm->getGlobalChecked(uv.name);
                    } else {
                        dummy->closed = Value::none();
                    }
                }
                dummy->location = &dummy->closed;
                closure->upvalues[i] = dummy;
            }
        }
    }
            
    int capturedFnIdx = fnIdx;
    Value currentSelf = frame->selfContext;
    Value currentClass = frame->classContext;
    closure->nativeFn = std::make_any<NativeCallable>(
        [vm, capturedFnIdx, closure, currentSelf, currentClass](const std::vector<Value>& args) -> Value {
            Value s = !helpers::nativeSelfStack.empty() ? helpers::nativeSelfStack.back() : currentSelf;
            Value c = !helpers::nativeClassStack.empty() ? helpers::nativeClassStack.back() : currentClass;
            return vm->callVMFunction(capturedFnIdx, args, closure, s, c);
        }
    );

    closure->paramNames = fn->paramNames;
    closure->isRef = fn->paramIsRef;
    closure->isConst = fn->paramIsConst;
    int defaultLimit = fn->maxArity;
    for (int j = fn->arity; j < defaultLimit; ++j) {
        closure->defaultValues.push_back(Value::uninit());
    }
    closure->restName = fn->restName;
    closure->kwargNames = fn->kwargNames;
    closure->kwargIsRef = fn->kwargIsRef;
    closure->kwargIsConst = fn->kwargIsConst;
    closure->kwargHasDefault = fn->kwargHasDefault;
    closure->kwargsName = fn->kwargsName;
    closure->owner_class = frame->closure ? frame->closure->owner_class : nullptr;
    
    // ★ 参数类型 / 返回类型从 values[] 取，不回读帧槽。
    //   values[] 布局见 BytecodeToHIR 的 CLOSURE：先每个参数的类型、再返回类型，
    //   之后才是 upvalue 的保活值。现代 JIT callout 不做全量写回（只按 StackMap
    //   保活），HIR 局部值根本不会落到帧槽上，按寄存器号回读必然拿到旧值。
    if (paramTypeCount > 0) {
        closure->paramTypesCount = paramTypeCount;
        closure->paramTypes = new Value[paramTypeCount];
        for (int i = 0; i < paramTypeCount; ++i) {
            closure->paramTypes[i] = Value::fromRawBits(values[i]);
        }
    }
    closure->returnType = Value::fromRawBits(values[paramTypeCount]);
    
    frame->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

// ============================================================================
// 补全：缺失 opcode 的 callout（复用解释器逻辑）
// ============================================================================

uint64_t jc2_jit_list_init() {
    JIT_CALLOUT_TRY
    Value res = Value(GcHeap::get().allocate<ObjList>());
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_list_append(uint64_t list_bits, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    Value listVal = Value::fromRawBits(list_bits);
    Value val = Value::fromRawBits(val_bits);
    if (listVal.isObjType(ObjType::LIST)) {
        if (val.isSpread()) {
            auto* sp = static_cast<ObjSpread*>(val.asObj());
            if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in list literal.");
            helpers::spreadPositional(sp->value, static_cast<ObjList*>(listVal.asObj())->mut());
        } else {
            static_cast<ObjList*>(listVal.asObj())->mut().push_back(val);
        }
    } else {
        JC2_THROW(RuntimeError, "LIST_APPEND target is not a list.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_set_init() {
    JIT_CALLOUT_TRY
    Value res = Value(GcHeap::get().allocate<ObjSet>());
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_append(uint64_t set_bits, uint64_t val_bits) {
    JIT_CALLOUT_TRY
    Value setVal = Value::fromRawBits(set_bits);
    Value val = Value::fromRawBits(val_bits);
    if (setVal.isObjType(ObjType::SET)) {
        if (val.isSpread()) {
            auto* sp = static_cast<ObjSpread*>(val.asObj());
            if (sp->isKeyword) JC2_THROW(TypeError, "keyword spread not allowed in set literal.");
            std::vector<Value> spreadValues;
            helpers::spreadPositional(sp->value, spreadValues);
            for (const auto& item : spreadValues) static_cast<ObjSet*>(setVal.asObj())->add(item);
        } else {
            static_cast<ObjSet*>(setVal.asObj())->add(val);
        }
    } else {
        JC2_THROW(RuntimeError, "SET_APPEND target is not a set.");
    }
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_matrix_comp_init() {
    JIT_CALLOUT_TRY
    ObjList* acc = GcHeap::get().allocate<ObjList>();
    Value res(acc);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_make_spread(uint64_t val_bits, uint32_t isKeyword) {
    JIT_CALLOUT_TRY
    ObjSpread* sp = GcHeap::get().allocate<ObjSpread>();
    Value res(sp);
    GcValueGuard guard(res);
    sp->value = Value::fromRawBits(val_bits);
    sp->isKeyword = (isKeyword != 0);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_stringify(uint64_t val_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value v = Value::fromRawBits(val_bits);
    Value res;
    if (v.isString()) {
        res = v;
    } else {
        auto [d, owner] = vm->findDunder(v, DUNDER_STR);
        if (d) {
            res = vm->callDunder(v, d, owner, {});
        } else {
            std::ostringstream oss;
            if (v.isUninit()) oss << "Uninitialized";
            else oss << v;
            res = Value(oss.str());
        }
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_assert_return_type(uint64_t a_bits) {
    JIT_CALLOUT_TRY
    VM::activeVM->execAssertReturnType(Value::fromRawBits(a_bits));
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_inherit(uint64_t sub_bits, uint64_t super_bits) {
    JIT_CALLOUT_TRY
    Value subClass = Value::fromRawBits(sub_bits);
    Value superClass = Value::fromRawBits(super_bits);
    if (!subClass.isClass() || !superClass.isClass()) JC2_THROW(RuntimeError, "Inheritance requires two classes.");
    auto sub = static_cast<ObjClass*>(subClass.asObj());
    auto sup = static_cast<ObjClass*>(superClass.asObj());
    if (sup->isTrait)
        JC2_THROW(TypeError, "'" + sup->name + "' is a trait; compose it with 'with', not 'extends'.");
    if (sub) sub->parent = sup;
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_match_init(uint64_t b_bits) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    Value val = Value::fromRawBits(b_bits);
    Value res;
    if (val.isInstance()) {
        auto [method, owner] = vm->findDunder(val, "__match__");
        if (method) {
            Value view = vm->callDunder(val, method, owner, {});
            if (view.as_bits != val.as_bits) {
                res = view;
            } else {
                res = val;
            }
        } else {
            res = val;
        }
    } else {
        res = val;
    }
    vm->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_global_ref(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    Value val = Value::fromRawBits(val_bits);
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
    if (vm->getConstGlobals().count(name)) JC2_THROW(RuntimeError, "Cannot modify const variable '" + name + "'.");
    if (!vm->hasGlobal(name) && vm->getNativeBuiltins().find(name) == vm->getNativeBuiltins().end() && vm->getBuiltinValue(name).isNone()) {
        JC2_THROW(RuntimeError, "Undefined variable '" + name + "'.");
    }
    vm->setGlobal(name, val);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_const_global(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    const std::string& name = chunk->constants[ic.nameIdx].asString();
    Value val = Value::fromRawBits(val_bits);
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot override context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot override context keyword 'namespace'.");
    if (vm->getConstGlobals().count(name)) JC2_THROW(RuntimeError, "Cannot redefine const variable '" + name + "'.");
    vm->setGlobal(name, val);
    vm->setConstGlobal(name);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_delete_global(uint32_t bx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    const std::string& name = chunk->constants[bx].asString();
    if (name == "<class>") JC2_THROW(SyntaxError, "cannot delete context keyword 'class'.");
    if (name == "<namespace>") JC2_THROW(SyntaxError, "cannot delete context keyword 'namespace'.");
    if (vm->getConstGlobals().count(name)) JC2_THROW(RuntimeError, "Cannot delete const variable '" + name + "'.");
    if (!vm->hasGlobal(name)) JC2_THROW(RuntimeError, "Undefined global variable '" + name + "'.");
    vm->removeGlobal(name);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_get_private(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    Value obj = Value::fromRawBits(obj_bits);
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value result;

    // ★ 私有属性读取不再在读取时绑定接收者：调用点会把当前 self 交给它。
    //   私有可见性由上面的 findPrivateMember 词法检查负责，与绑定无关。
    auto bindPrivate = [](ObjClosure* rawMethod, ObjClass*, Value) -> Value {
        return Value(rawMethod);
    };

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, inst, keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
            JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdv->isFunctionClosure()) {
            result = bindPrivate(pdv->asFunction(), foundIn ? foundIn : owner, Value(inst));
        } else {
            result = *pdv;
        }
    } else if (obj.isClass()) {
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
            JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdv->isFunctionClosure()) {
            result = bindPrivate(pdv->asFunction(), foundIn ? foundIn : owner, Value::none());
        } else {
            result = *pdv;
        }
    } else {
        JC2_THROW(RuntimeError, "Cannot get private property on this type.");
    }

    frame->jitReturnSlot = result;
    return result.as_bits;
    JIT_CALLOUT_CATCH
}

void jc2_jit_set_private(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, inst, keyVal.asString(), pdv, pdf, lexical, &foundIn, true)) {
            JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdf.is_const) JC2_THROW(RuntimeError, "Cannot modify const private property '" + keyVal.asString() + "'.");
        bool classFieldDecl = false;
        if (foundIn && !inst->hasPrivate(foundIn, keyVal.asString())) {
            const PropertyDescriptor* ce = foundIn->ownPrivate(keyVal.asString());
            classFieldDecl = (ce && ce->is_field_decl);
        }
        if (classFieldDecl) {
            inst->putPrivate(foundIn, keyVal.asString(), val, false);
        } else {
            *pdv = val;
        }
    } else if (obj.isClass()) {
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        ObjClass* lexical = frame->closure ? frame->closure->owner_class : nullptr;
        Value* pdv = nullptr; PropFlags pdf;
        ObjClass* foundIn = nullptr;
        if (!VM::findPrivateMember(owner, static_cast<ObjInstance*>(nullptr), keyVal.asString(), pdv, pdf, lexical, &foundIn)) {
            JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' is not accessible on this receiver.");
        }
        if (pdf.is_const) JC2_THROW(RuntimeError, "Cannot modify const private static property '" + keyVal.asString() + "'.");
        *pdv = val;
    } else {
        JC2_THROW(RuntimeError, "Cannot set private property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_private(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        if (inst->hasPrivate(owner, keyVal.asString())) JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' already defined.");

        inst->putPrivate(owner, keyVal.asString(), val, false);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        auto it = cls->properties.find(keyVal.asString());
        if (it != cls->properties.end() && !it->second.is_field_decl && it->second.is_local) JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' already defined.");
        cls->properties[keyVal.asString()] = {val, false, true, false, true, false};
    } else {
        JC2_THROW(RuntimeError, "Cannot set private property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_private_const(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {

    JIT_CALLOUT_TRY
    VM* vm = VM::activeVM;
    CallFrame* frame = vm->getCurrentFrame();
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        ObjClass* owner = frame->classContext.isClass() ? static_cast<ObjClass*>(frame->classContext.asObj()) : nullptr;
        if (!owner) errAccessPrivateOutsideClass();
        if (inst->hasPrivate(owner, keyVal.asString())) JC2_THROW(RuntimeError, "Private property '" + keyVal.asString() + "' already defined.");

        inst->putPrivate(owner, keyVal.asString(), val, true);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        auto it = cls->properties.find(keyVal.asString());
        if (it != cls->properties.end() && !it->second.is_field_decl && it->second.is_local) JC2_THROW(RuntimeError, "Private static property '" + keyVal.asString() + "' already defined.");
        cls->properties[keyVal.asString()] = {val, true, true, false, true, false};
    } else {
        JC2_THROW(RuntimeError, "Cannot set private property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_prop(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        std::string keyStr = keyVal.asString();
        const PropFlags pdesc = inst->propFlags(keyStr);
        if (inst->ownHas(keyStr)) {if (pdesc.is_local) JC2_THROW(RuntimeError, "Cannot access private property '" + keyStr + "' externally.");
            JC2_THROW(RuntimeError, "Property '" + keyStr + "' already defined.");}

        inst->ownPut(keyStr, val, false, false);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        std::string keyStr = keyVal.asString();
        auto it = cls->properties.find(keyStr);
        if (it != cls->properties.end()) JC2_THROW(RuntimeError, "Static property '" + keyStr + "' already defined.");
        cls->properties[keyStr] = {val, false, false, false, true};
    } else {
        JC2_THROW(RuntimeError, "Cannot define property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_define_prop_const(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    InlineCache& ic = const_cast<InlineCache&>(chunk->inlineCaches[icIdx]);
    Value keyVal = chunk->constants[ic.nameIdx];
    Value obj = Value::fromRawBits(obj_bits);
    Value val = Value::fromRawBits(val_bits);

    if (obj.isInstance()) {
        auto inst = obj.asInstance();
        inst->checkModify();
        std::string keyStr = keyVal.asString();
        const PropFlags pdesc = inst->propFlags(keyStr);
        if (inst->ownHas(keyStr)) {if (pdesc.is_local) JC2_THROW(RuntimeError, "Cannot access private property '" + keyStr + "' externally.");
            JC2_THROW(RuntimeError, "Property '" + keyStr + "' already defined.");}

        inst->ownPut(keyStr, val, true, false);
    } else if (obj.isClass()) {
        auto cls = static_cast<ObjClass*>(obj.asObj());
        std::string keyStr = keyVal.asString();
        auto it = cls->properties.find(keyStr);
        if (it != cls->properties.end()) JC2_THROW(RuntimeError, "Static property '" + keyStr + "' already defined.");
        cls->properties[keyStr] = {val, true, false, false, true};
    } else {
        JC2_THROW(RuntimeError, "Cannot define property on this type.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_method(uint64_t class_bits, uint64_t closure_bits, uint32_t nameIdx, const Chunk* chunk, int kind) {
    JIT_CALLOUT_TRY
    const std::string& methodName = chunk->constants[nameIdx].asString();
    Value classVal = Value::fromRawBits(class_bits);
    Value closureVal = Value::fromRawBits(closure_bits);
    if (!classVal.isClass()) JC2_THROW(RuntimeError, "METHOD requires a class.");
    auto cls = static_cast<ObjClass*>(classVal.asObj());
    if (closureVal.isFunctionClosure()) {
        ObjClosure* fn = closureVal.asFunction();
        bool isPrivate = (kind & 1) != 0;
        bool isConst = (kind & 2) != 0;
        bool isAbstract = (kind & 4) != 0;
        // ★ 与解释器的 METHOD 同一分流：生命周期钩子进专用槽位，不进成员表
        if (methodName == JC2_USER_INIT_NAME || methodName == "<finalize>" || methodName == JC2_FIELD_INIT_NAME) {
            fn->owner_class = cls;
            PropertyDescriptor pd{closureVal, false, false, isAbstract};
            if (methodName == JC2_USER_INIT_NAME) cls->initFn = pd;
            else if (methodName == "<finalize>") cls->finalizeFn = pd;
            else cls->fieldInitFn = pd;
            return;
        }
        if (isPrivate) {
            fn->is_local = true;
            fn->owner_class = cls;
            // ★ 与解释器的 METHOD_PRIVATE 同一落点：私有方法只进本类私有表（纯名字），
            //   原先 JIT 写 properties、解释器写 members，两条路径的表都不一样。
            if (cls) {
                cls->privateMembers[methodName] = {closureVal, isConst, true, isAbstract};
            }
        } else {
            if (cls) {
                fn->owner_class = cls;   // 与解释器一致：私有属性按词法解析要用定义类
                // ★ 与解释器的 OpCode::METHOD 保持同一套校验：覆盖 trait 默认方法
                //   必须签名一致。JIT 走的是独立实现，漏了这里就等于给 JIT 开后门。
                checkTraitDefaultOverride(cls, methodName, fn);
                cls->properties[methodName] = {closureVal, isConst, false, isAbstract};
                cls->ownMembers.insert(methodName);
            }
        }
    } else {
        JC2_THROW(RuntimeError, "Invalid closure type for method.");
    }
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_with_trait(uint64_t cls_bits, uint64_t trait_bits) {
    JIT_CALLOUT_TRY
    Value classVal = Value::fromRawBits(cls_bits);
    Value traitVal = Value::fromRawBits(trait_bits);
    if (!classVal.isClass() || !traitVal.isClass()) JC2_THROW(RuntimeError, "WITH_TRAIT requires two classes.");
    auto cls = static_cast<ObjClass*>(classVal.asObj());
    auto tr = static_cast<ObjClass*>(traitVal.asObj());
    if (!tr->isTrait) JC2_THROW(TypeError, "'" + tr->name + "' is not a trait.");
    applyTrait(cls, tr, cls->ownMembers);
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_freeze_class(uint64_t cls_bits) {
    JIT_CALLOUT_TRY
    Value classVal = Value::fromRawBits(cls_bits);
    if (!classVal.isClass()) JC2_THROW(RuntimeError, "FREEZE_CLASS requires a class.");
    auto cls = static_cast<ObjClass*>(classVal.asObj());
    cls->is_frozen = true;
    JIT_CALLOUT_CATCH_VOID
}

void jc2_jit_matrix_comp_append(uint64_t acc_bits, uint64_t elem_bits) {
    JIT_CALLOUT_TRY
    Value elem = Value::fromRawBits(elem_bits);
    Value m;
    if (elem.isObjType(ObjType::REAL_MATRIX) || elem.isObjType(ObjType::COMPLEX_MATRIX) || elem.isObjType(ObjType::SYM_MATRIX)) {
        m = elem;
    } else if (elem.isSymbolic()) {
        m = Value(SymMatrix(1, 1, { elem.asSymbolic() }));
    } else if (elem.isComplex()) {
        m = Value(ComplexMatrix(1, 1, { elem.asComplex() }));
    } else if (elem.isNumber() || elem.isBigInt() || elem.isObjType(ObjType::FRACTION)) {
        try {
            m = Value(RealMatrix(1, 1, { elem.asFloat() }));
        } catch (...) {
            JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
        }
    } else {
        JC2_THROW(RuntimeError, "Matrix elements must be numeric, complex, or symbolic. Use @[...] for lists.");
    }
    GcValueGuard mGuard(m);
    static_cast<ObjList*>(Value::fromRawBits(acc_bits).asObj())->vec.push_back(m);
    JIT_CALLOUT_CATCH_VOID
}

uint64_t jc2_jit_matrix_comp_end(uint64_t acc_bits) {
    JIT_CALLOUT_TRY
    Value accVal = Value::fromRawBits(acc_bits);
    auto l = static_cast<ObjList*>(accVal.asObj());
    auto& vec = l->vec;
    Value rowResult;
    if (vec.empty()) {
        rowResult = Value(RealMatrix(1, 0));
    } else {
        bool hasComplex = false, hasSymbolic = false;
        for (const auto& v : vec) {
            if (v.isObjType(ObjType::COMPLEX_MATRIX)) hasComplex = true;
            if (v.isObjType(ObjType::SYM_MATRIX)) hasSymbolic = true;
        }
        try {
            for (int j = 0; j < static_cast<int>(vec.size()); ++j) {
                Value cell = vec[j];
                if (hasSymbolic) {
                    if (cell.isObjType(ObjType::REAL_MATRIX) || cell.isObjType(ObjType::COMPLEX_MATRIX)) {
                        cell = Value(cell.asSymMatrix());
                    }
                } else if (hasComplex && cell.isObjType(ObjType::REAL_MATRIX)) {
                    cell = Value(cell.asComplexMatrix());
                }
                if (rowResult.isNone()) {
                    rowResult = cell;
                } else {
                    if (hasSymbolic)
                        rowResult = Value(static_cast<ObjSymMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjSymMatrix*>(cell.asObj())->mat));
                    else if (hasComplex)
                        rowResult = Value(static_cast<ObjComplexMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjComplexMatrix*>(cell.asObj())->mat));
                    else
                        rowResult = Value(static_cast<ObjRealMatrix*>(rowResult.asObj())->mat.integR(static_cast<ObjRealMatrix*>(cell.asObj())->mat));
                }
            }
        } catch (const jc::Jc2Error& e) {
            JC2_THROW(RuntimeError, "Matrix comprehension concatenation failed: " + e.message);
        } catch (...) {
            JC2_THROW(RuntimeError, "Matrix comprehension concatenation failed.");
        }
    }
    VM::activeVM->getCurrentFrame()->jitReturnSlot = rowResult;
    return rowResult.as_bits;
    JIT_CALLOUT_CATCH
}

uint64_t jc2_jit_match_shape(uint64_t b_bits, uint32_t shapeIdx, const Chunk* chunk) {
    JIT_CALLOUT_TRY
    const auto& sp = chunk->shapePatterns[shapeIdx];
    uint32_t minRows = sp.minRows, maxRows = sp.maxRows, minCols = sp.minCols, maxCols = sp.maxCols;
    uint8_t exactMask = sp.exactMask;
    Value val = Value::fromRawBits(b_bits);
    bool matched = false;
    bool is1DPattern = (exactMask & 2) != 0;

    if (val.isObjType(ObjType::LIST)) {
        if (is1DPattern) {
            uint32_t len = static_cast<uint32_t>(static_cast<ObjList*>(val.asObj())->vec.size());
            matched = (len >= minCols && (maxCols == 0xFFFFFFFF || len <= maxCols));
        }
    } else if (val.isObjType(ObjType::REAL_MATRIX)) {
        const auto& m = static_cast<ObjRealMatrix*>(val.asObj())->mat;
        if (is1DPattern) {
            matched = false;
        } else {
            bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
            bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
            if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
            else matched = rMatch && cMatch;
        }
    } else if (val.isObjType(ObjType::COMPLEX_MATRIX)) {
        const auto& m = static_cast<ObjComplexMatrix*>(val.asObj())->mat;
        if (is1DPattern) {
            matched = false;
        } else {
            bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
            bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
            if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
            else matched = rMatch && cMatch;
        }
    } else if (val.isObjType(ObjType::SYM_MATRIX)) {
        const auto& m = static_cast<ObjSymMatrix*>(val.asObj())->mat;
        if (is1DPattern) {
            matched = false;
        } else {
            bool rMatch = (static_cast<uint32_t>(m.getRows()) >= minRows && (maxRows == 0xFFFFFFFF || static_cast<uint32_t>(m.getRows()) <= maxRows));
            bool cMatch = (static_cast<uint32_t>(m.getCols()) >= minCols && (maxCols == 0xFFFFFFFF || static_cast<uint32_t>(m.getCols()) <= maxCols));
            if (minRows == 1 && minCols == 0 && m.getRows() == 0 && m.getCols() == 0) matched = true;
            else matched = rMatch && cMatch;
        }
    }

    Value res = Value(matched);
    VM::activeVM->getCurrentFrame()->jitReturnSlot = res;
    return res.as_bits;
    JIT_CALLOUT_CATCH
}

} // namespace jc



