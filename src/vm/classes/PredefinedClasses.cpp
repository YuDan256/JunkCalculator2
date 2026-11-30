#include "vm/PredefinedClasses.h"
#include "vm/VM.h"
#include "vm/classes/PredefinedClassesInternal.h"

namespace jc {

void registerPredefinedClasses() {
    if (!VM::activeVM) return;
    registerRangeClasses();
    registerAstClasses();
    registerExceptionClass();
    registerBaseNumClass();
    registerBuiltinExceptionClasses();
}

}  // namespace jc
