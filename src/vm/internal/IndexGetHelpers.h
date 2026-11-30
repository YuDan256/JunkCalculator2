#ifndef JC2_VM_INTERNAL_INDEX_GET_HELPERS_H
#define JC2_VM_INTERNAL_INDEX_GET_HELPERS_H

#include "vm/VM.h"

namespace jc {

// 一维索引读取中解释器与 JIT callout 共用的分支：字典、命名空间、类静态域、slice。

inline void dictIndexGetOnce(ObjDict* dict, const Value& idx, bool noThrow, Value& result) {
    auto it = dict->keyMap.find(idx);
    if (it == dict->keyMap.end()) {
        if (noThrow) result = Value::uninit();
        else JC2_THROW(RuntimeError, "Key '" + idx.toRepr() + "' not found.");
    } else {
        result = dict->values[it->second];
    }
}

inline void namespaceIndexGetOnce(ObjNamespace* ns, const Value& idx, bool noThrow, Value& result) {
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
}

inline void classIndexGetOnce(ObjClass* cls, ObjClass* ctxOwner, const Value& idx, bool noThrow, Value& result) {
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
}

inline void sliceIndexGetOnce(const Value& obj, const Value& idx, bool noThrow, Value& result) {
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
}

inline void unsupportedIndexGet(bool noThrow, Value& result) {
    if (noThrow) result = Value::uninit();
    else JC2_THROW(RuntimeError, "Unsupported 1D index get.");
}

}  // namespace jc

#endif  // JC2_VM_INTERNAL_INDEX_GET_HELPERS_H
