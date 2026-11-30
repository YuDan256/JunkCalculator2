#ifndef JC2_VM_INTERNAL_VM_INDEX_SET_H
#define JC2_VM_INTERNAL_VM_INDEX_SET_H

#include "vm/VM.h"
#include "memory/GcHeap.h"

namespace jc {

inline Value vmIndexSetCore(VM* vm, Value obj, std::vector<Value>& args, Value val) {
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


}  // namespace jc

#endif  // JC2_VM_INTERNAL_VM_INDEX_SET_H

