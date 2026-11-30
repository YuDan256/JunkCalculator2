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

void registerRangeClasses() {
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

    VM::activeVM->registerBuiltinValue("range", Value(rangeClass));
    VM::activeVM->registerBuiltinValue("<range_iterator>", Value(rangeIterClass));
}

}  // namespace jc

