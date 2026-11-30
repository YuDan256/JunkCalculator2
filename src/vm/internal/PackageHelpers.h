#ifndef JC2_VM_INTERNAL_PACKAGE_HELPERS_H
#define JC2_VM_INTERNAL_PACKAGE_HELPERS_H

#include "vm/VM.h"
#include "memory/GcHeap.h"

namespace jc {

// Two-phase merge: build the complete result first, then swap it in.
// A conflict or allocation failure leaves target exactly as it was.
inline void mergeIncludedNamespace(ObjNamespace* target, ObjNamespace* src) {
    if (!target || !src || target == src) return;
    target->checkModify();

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

}  // namespace jc

#endif  // JC2_VM_INTERNAL_PACKAGE_HELPERS_H
