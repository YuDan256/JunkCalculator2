#include "vm/VM.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/ops/KeyLookup.h"
#include "memory/GcHeap.h"

namespace jc {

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

Step VM::dispatchDunder(const Value& receiver, const std::string& method,
                        const std::vector<Value>& args, bool& found) {
    found = false;
    auto [fn, owner] = findDunder(receiver, method);
    if (!fn) return {StepKind::Done, Value::none()};
    found = true;
    if (fn->isBytecode()) {
        Step s;
        s.kind = StepKind::Suspend;
        s.receiver = receiver;
        s.method = method;
        s.args = args;
        return s;
    }
    return {StepKind::Done, callDunder(receiver, fn, owner, args)};
}

std::shared_ptr<Continuation> VM::makeRenderOperation(std::vector<Value> items, PrintOptions options,
                                                       bool printMode, std::string sep, std::string end) {    struct Action {
        enum class Kind { Value, Text } kind = Kind::Text;
        Value value;
        std::string text;
        const void* cleanup = nullptr;
        bool nested = false;
    };

    struct RenderCall {
        VM* vm = nullptr;
        PrintOptions options;
        PrintBudget budget{options};
        bool printMode = false;
        std::string sep;
        std::string end;
        std::string output;
        std::vector<Action> pending;
        std::vector<const void*> active;
        Value awaitedTarget;
        std::string awaitedMethod;
        bool awaiting = false;

        explicit RenderCall(const PrintOptions& opts) : options(opts), budget(opts) {}

        void mark() {
            GcHeap& heap = GcHeap::get();
            heap.markValue(awaitedTarget);
            for (auto& a : pending) {
                if (a.kind == Action::Kind::Value) heap.markValue(a.value);
            }
            for (const void* p : active) {
                heap.markObj(const_cast<Obj*>(static_cast<const Obj*>(p)));
            }
        }

        void pushText(std::string text, const void* cleanup = nullptr) {
            Action a;
            a.kind = Action::Kind::Text;
            a.text = std::move(text);
            a.cleanup = cleanup;
            pending.push_back(std::move(a));
        }

        void pushValue(const Value& v, bool nested = false) {
            Action a;
            a.kind = Action::Kind::Value;
            a.value = v;
            a.nested = nested;
            pending.push_back(std::move(a));
        }

        Step suspend(const Value& target, const char* method) {
            awaiting = true;
            awaitedTarget = target;
            awaitedMethod = method;
            Step s;
            s.kind = StepKind::Suspend;
            s.receiver = target;
            s.method = method;
            return s;
        }

        Step done() {
            if (printMode) {
                std::cout << output << end << std::flush;
                return {StepKind::Done, Value::none()};
            }
            return {StepKind::Done, Value(output)};
        }

        void renderLeaf(const Value& v, bool nested = false) {
            std::ostringstream oss;
            std::vector<const void*> visited;
            PrintOptions leafOptions = options;
            leafOptions.quoteStrings = leafOptions.quoteStrings || nested;
            printValue(oss, v, leafOptions, budget, visited);
            output += oss.str();
        }

        void expandList(ObjList* list) {
            if (std::find(active.begin(), active.end(), list) != active.end()) {
                output += "@[...]";
                return;
            }
            active.push_back(list);
            output += "@[";
            pushText("]", list);
            size_t limit = options.elems > 0
                ? std::min(list->vec.size(), static_cast<size_t>(options.elems))
                : list->vec.size();
            bool truncated = limit < list->vec.size();
            if (limit == 0 && truncated) {
                output += "...";
                return;
            }
            if (truncated) pushText(", ...");
            for (size_t i = limit; i-- > 0;) {
                pushValue(list->vec[i], true);
                if (i > 0) pushText(", ");
            }
        }

        void expandDict(ObjDict* dict) {
            if (std::find(active.begin(), active.end(), dict) != active.end()) {
                output += "%{...}";
                return;
            }
            active.push_back(dict);
            output += "%{";
            pushText("}", dict);
            size_t limit = options.elems > 0 ? static_cast<size_t>(options.elems) : SIZE_MAX;
            std::vector<std::pair<Value, Value>> entries;
            for (size_t i = 0; i < dict->storageSize() && entries.size() < limit; ++i) {
                if (dict->isAlive(i)) entries.emplace_back(dict->keyAt(i), dict->values[i]);
            }
            bool truncated = entries.size() < dict->liveSize();
            if (truncated) pushText(", ...");
            for (size_t i = entries.size(); i-- > 0;) {
                pushValue(entries[i].second, true);
                pushText(": ");
                pushValue(entries[i].first, true);
                if (i > 0) pushText(", ");
            }
        }

        void expandSet(ObjSet* set) {
            if (std::find(active.begin(), active.end(), set) != active.end()) {
                output += "@{...}";
                return;
            }
            active.push_back(set);
            output += "@{";
            pushText("}", set);
            size_t limit = options.elems > 0 ? static_cast<size_t>(options.elems) : SIZE_MAX;
            std::vector<Value> entries;
            for (size_t i = 0; i < set->storageSize() && entries.size() < limit; ++i) {
                if (set->isAlive(i)) entries.push_back(set->keyAt(i));
            }
            bool truncated = entries.size() < set->liveSize();
            if (truncated) pushText(", ...");
            for (size_t i = entries.size(); i-- > 0;) {
                pushValue(entries[i], true);
                if (i > 0) pushText(", ");
            }
        }

        Step process(Value v, bool nested) {
            if (v.isObjType(ObjType::LIST)) {
                if (!budget.take()) { output += "..."; return {StepKind::Done, Value(output)}; }
                expandList(static_cast<ObjList*>(v.asObj()));
                return {StepKind::Suspend};
            }
            if (v.isObjType(ObjType::DICT)) {
                if (!budget.take()) { output += "..."; return {StepKind::Done, Value(output)}; }
                expandDict(static_cast<ObjDict*>(v.asObj()));
                return {StepKind::Suspend};
            }
            if (v.isObjType(ObjType::SET)) {
                if (!budget.take()) { output += "..."; return {StepKind::Done, Value(output)}; }
                expandSet(static_cast<ObjSet*>(v.asObj()));
                return {StepKind::Suspend};
            }
            if (v.isInstance()) {
                const char* methodName = options.useRepr ? "__repr__" : "__str__";
                bool found = false;
                Step step = vm->dispatchDunder(v, methodName, {}, found);
                if (!found && options.useRepr) {
                    methodName = "__str__";
                    step = vm->dispatchDunder(v, methodName, {}, found);
                }
                if (found) {
                    if (step.kind == StepKind::Suspend) {
                        if (!budget.take()) { output += "..."; return {StepKind::Done, Value(output)}; }
                        awaiting = true;
                        awaitedTarget = v;
                        awaitedMethod = methodName;
                        return step;
                    }
                    if (step.value.isString()) output += step.value.asString();
                    else renderLeaf(step.value, nested);
                    return {StepKind::Suspend};
                }
            }
            renderLeaf(v, nested);
            return {StepKind::Suspend};
        }

        Step run(Value input) {
            if (awaiting) {
                if (!input.isNone() && !input.isString()) renderLeaf(input);
                else if (input.isString()) output += input.asString();
                awaiting = false;
            }
            while (!pending.empty()) {
                Action a = std::move(pending.back());
                pending.pop_back();
                if (a.kind == Action::Kind::Text) {
                    output += a.text;
                    if (a.cleanup) {
                        auto it = std::find(active.begin(), active.end(), a.cleanup);
                        if (it != active.end()) active.erase(it);
                    }
                    continue;
                }
                // Sentinel Suspend returned by process means "continue with stack";
                // actual suspension is signalled by awaiting.
                process(a.value, a.nested);
                if (awaiting) {
                    Step s;
                    s.kind = StepKind::Suspend;
                    s.receiver = awaitedTarget;
                    s.method = awaitedMethod;
                    return s;
                }
            }
            return done();
        }
    };

    auto call = std::make_shared<RenderCall>(options);
    call->vm = this;
    call->printMode = printMode;
    call->sep = std::move(sep);
    call->end = std::move(end);
    for (size_t i = items.size(); i-- > 0;) {
        call->pushValue(items[i]);
        if (printMode && i > 0) call->pushText(call->sep);
    }
    auto op = std::make_shared<Continuation>();
    op->resume = [call](Value input) { return call->run(std::move(input)); };
    op->mark = [call]() { call->mark(); };
    return op;
}

Value VM::renderValue(const Value& value) {
    PrintOptions options;
    auto operation = makeRenderOperation({value}, options, false, " ", "\n");
    externalOperations.push_back(operation);
    struct OperationRootGuard {
        std::vector<std::shared_ptr<Continuation>>& roots;
        ~OperationRootGuard() { if (!roots.empty()) roots.pop_back(); }
    } guard{externalOperations};

    Value input = Value::none();
    while (true) {
        Step step = operation->resume(input);
        if (step.kind == StepKind::Done) return step.value;
        if (step.kind != StepKind::Suspend) {
            JC2_THROW(InternalError, "renderValue(): unsupported suspension.");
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
        input = invoke(invocation);
    }
}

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


}  // namespace jc

