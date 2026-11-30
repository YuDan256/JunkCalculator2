#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/internal/ClassTrait.h"
#include "memory/GcHeap.h"

namespace jc {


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

}  // namespace jc

