#include "ExtensionBridge.h"
#include "../vm/HelpRouter.h"
#include "../vm/BuiltinRegistry.h"
#include "../vm/VM.h"
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace jc {

thread_local std::vector<Value> nativeTempRefs;

static inline Value from_handle(JC2_ValueHandle h) {
    Value v;
    v.as_bits = h;
    if (v.isObj()) v.asObj()->refCount++;
    return v;
}

static inline JC2_ValueHandle protect(const Value& v) {
    if (v.isObj()) nativeTempRefs.push_back(v);
    return v.as_bits;
}

static JC2_ValueHandle host_make_none(JC2_VMContext) { return Value::none().as_bits; }
static JC2_ValueHandle host_make_bool(JC2_VMContext, bool b) { return Value(b).as_bits; }
static JC2_ValueHandle host_make_int(JC2_VMContext, int32_t i) { return Value(i).as_bits; }
static JC2_ValueHandle host_make_float(JC2_VMContext, double d) { return Value(d).as_bits; }
static JC2_ValueHandle host_make_string(JC2_VMContext, const char* str, size_t len) {
    return protect(Value(std::string(str, len)));
}
static JC2_ValueHandle host_make_complex(JC2_VMContext, double r, double i) {
    return protect(Value(Complex(r, i)));
}

static bool host_is_none(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isNone(); }
static bool host_is_uninit(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isUninit(); }
static bool host_is_bool(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isBool(); }
static bool host_is_int(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isInt32(); }
static bool host_is_float(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isFloat(); }
static bool host_is_string(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isString(); }
static bool host_is_complex(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isObjType(ObjType::COMPLEX); }
static bool host_is_instance(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isInstance(); }
static bool host_is_type(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).isType(); }

static JC2_ValueHandle host_get_type(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    std::vector<std::variant<BuiltinType, ObjClass*>> newTypes;
    if (val.isType()) {
        newTypes.push_back(BuiltinType::TYPE_DEF);
    } else if (val.isClass()) {
        newTypes.push_back(BuiltinType::CLASS);
    } else if (val.isInstance()) {
        newTypes.push_back(val.asInstance()->classDef);
    } else {
        BuiltinType vbt = BuiltinType::ANY;
        if (val.isInt32() || val.isBigInt()) vbt = BuiltinType::INT;
        else if (val.isFloat()) vbt = BuiltinType::FLOAT;
        else if (val.isString()) vbt = BuiltinType::STRING;
        else if (val.isBool()) vbt = BuiltinType::BOOL;
        else if (val.isNone()) vbt = BuiltinType::NONE_TYPE;
        else if (val.isObjType(ObjType::LIST)) vbt = BuiltinType::LIST;
        else if (val.isObjType(ObjType::DICT)) vbt = BuiltinType::DICT;
        else if (val.isObjType(ObjType::SET)) vbt = BuiltinType::SET;
        else if (val.isObjType(ObjType::FRACTION)) vbt = BuiltinType::FRACTION;
        else if (val.isObjType(ObjType::COMPLEX)) vbt = BuiltinType::COMPLEX;
        else if (val.isObjType(ObjType::SYMBOLIC)) vbt = BuiltinType::SYMBOLIC;
        else if (val.isObjType(ObjType::REAL_MATRIX)) vbt = BuiltinType::REALMAT;
        else if (val.isObjType(ObjType::COMPLEX_MATRIX)) vbt = BuiltinType::COMPLEXMAT;
        else if (val.isFunctionClosure()) vbt = BuiltinType::FUNC;
        else if (val.isObjType(ObjType::NAMESPACE)) vbt = BuiltinType::NAMESPACE;
        else if (val.isObjType(ObjType::SLICE)) vbt = BuiltinType::SLICE;
        else if (val.isTask()) vbt = BuiltinType::TASK;
        newTypes.push_back(vbt);
    }
    return protect(Value(internType(std::move(newTypes))));
}

static const char* host_type_name(JC2_VMContext, JC2_ValueHandle v, size_t* out_len) {
    Value val = from_handle(v);
    if (val.isType()) {
        ObjString* s = internString(static_cast<ObjTypeDef*>(val.asObj())->name());
        if (out_len) *out_len = s->str.length();
        return s->str.c_str();
    }
    return nullptr;
}

static JC2_ValueHandle host_type_union(JC2_VMContext, JC2_ValueHandle t1, JC2_ValueHandle t2) {
    try { return protect(from_handle(t1) | from_handle(t2)); }
    catch (...) { return Value::none().as_bits; }
}

static JC2_ValueHandle host_type_intersect(JC2_VMContext, JC2_ValueHandle t1, JC2_ValueHandle t2) {
    try { return protect(from_handle(t1) & from_handle(t2)); }
    catch (...) { return Value::none().as_bits; }
}

static bool host_check_type(JC2_VMContext, JC2_ValueHandle v, JC2_ValueHandle t) {
    Value val = from_handle(v);
    Value typeObj = from_handle(t);
    if (typeObj.isClass()) {
        ObjClass* expectedClass = static_cast<ObjClass*>(typeObj.asObj());
        return val.isInstance() && val.asInstance()->classDef->conformsTo(expectedClass);
    }
    if (typeObj.isType()) {
        return VM::activeVM ? VM::activeVM->checkValueType(val, static_cast<ObjTypeDef*>(typeObj.asObj())) : false;
    }
    return false;
}

static bool host_as_bool(JC2_VMContext, JC2_ValueHandle v) { return from_handle(v).truthy(); }
static int32_t host_as_int(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isInt32()) return val.asInt32();
    if (val.isBigInt()) return static_cast<int32_t>(val.asBigInt().toInt64());
    if (val.isFloat()) return static_cast<int32_t>(val.asFloatRaw());
    if (val.isBool()) return val.asBool() ? 1 : 0;
    return static_cast<int32_t>(val.asFloat());
}
static double host_as_float(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isBigInt()) return std::stod(val.asBigInt().toString());
    return val.asFloat();
}
static const char* host_as_string(JC2_VMContext, JC2_ValueHandle v, size_t* out_len) {
    Value val = from_handle(v);
    if (!val.isString()) return nullptr;
    const std::string& s = val.asString();
    if (out_len) *out_len = s.length();
    return s.c_str();
}

static double host_complex_get_real(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isObjType(ObjType::COMPLEX)) return static_cast<ObjComplex*>(val.asObj())->comp.real;
    if (val.isNumber()) return val.asFloat();
    return 0.0;
}

static double host_complex_get_imag(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isObjType(ObjType::COMPLEX)) return static_cast<ObjComplex*>(val.asObj())->comp.imag;
    return 0.0;
}

static JC2_ValueHandle host_make_class(JC2_VMContext, const char* name) {
    ObjClass* cls = GcHeap::get().allocate<ObjClass>();
    cls->name = name;
    cls->is_native = true;
    return protect(Value(cls));
}

static JC2_ValueHandle host_make_instance(JC2_VMContext, JC2_ValueHandle class_handle) {
    Value clsVal = from_handle(class_handle);
    if (!clsVal.isClass()) JC2_THROW(TypeError, "make_instance expects a Class handle.");
    ObjInstance* inst = GcHeap::get().allocate<ObjInstance>();
    inst->classDef = static_cast<ObjClass*>(clsVal.asObj());
    return protect(Value(inst));
}

static void host_bind_method(JC2_VMContext, JC2_ValueHandle class_handle, const char* name, JC2_NativeFunc fn, int required_count, const char** param_names, int param_count, const char* rest_name, const char** kwarg_names, int kwarg_count, const char* kwargs_name, int kwarg_default_count, void* user_data) {
    Value clsVal = from_handle(class_handle);
    if (!clsVal.isClass()) JC2_THROW(TypeError, "bind_method expects a Class handle.");
    ObjClass* cls = static_cast<ObjClass*>(clsVal.asObj());

    NativeCallable callable = [fn, user_data](const std::vector<Value>& args) -> Value {
        size_t old_size = nativeTempRefs.size();
        std::vector<JC2_ValueHandle> c_args;
        c_args.reserve(args.size() + 1);
        if (!jc::helpers::nativeSelfStack.empty()) {
            c_args.push_back(jc::helpers::nativeSelfStack.back().as_bits);
        } else {
            c_args.push_back(Value::none().as_bits);
        }
        for (size_t i = 0; i < args.size(); ++i) c_args.push_back(args[i].as_bits);
        try {
            JC2_ValueHandle res = fn(VM::activeVM, static_cast<int>(c_args.size()), c_args.data(), user_data);
            Value ret = from_handle(res);
            nativeTempRefs.resize(old_size);
            return ret;
        } catch (...) {
            nativeTempRefs.resize(old_size);
            throw;
        }
    };

    auto closure = GcHeap::get().allocate<ObjClosure>(std::vector<std::string>{}, std::vector<bool>{}, name, nullptr);
    closure->nativeFn = std::make_any<NativeCallable>(callable);

    bool hasRest = rest_name && rest_name[0];
    closure->restName = hasRest ? rest_name : "";
    if (param_count > 0) {
        for (int i = 0; i < param_count; ++i) {
            closure->paramNames.push_back(param_names[i]);
            closure->isRef.push_back(false);
        }
        for (int i = required_count; i < param_count; ++i) {
            closure->defaultValues.push_back(Value::none());
        }
    } else if (!hasRest) {
        int max_arity = param_count > 0 ? param_count : required_count;
        for (int i = 0; i < max_arity; ++i) {
            closure->paramNames.push_back("_" + std::to_string(i));
            closure->isRef.push_back(false);
        }
        for (int i = required_count; i < max_arity; ++i) {
            closure->defaultValues.push_back(Value::none());
        }
    }
    if (kwarg_count > 0) {
        for (int i = 0; i < kwarg_count; ++i) closure->kwargNames.push_back(kwarg_names[i]);
    }
    if (kwargs_name && kwargs_name[0]) closure->kwargsName = kwargs_name;
    closure->setKwargDefaultsFromCount(kwarg_default_count);

    cls->properties[name] = {Value(closure), false, false};
}

static void host_set_native_data(JC2_VMContext, JC2_ValueHandle instance, void* data, JC2_NativeDestructor dtor) {
    Value val = from_handle(instance);
    if (val.isInstance()) {
        auto inst = val.asInstance();
        inst->c_nativeData = data;
        inst->c_nativeDtor = dtor;
    }
}

static void* host_get_native_data(JC2_VMContext, JC2_ValueHandle instance) {
    Value val = from_handle(instance);
    if (val.isInstance()) {
        return val.asInstance()->c_nativeData;
    }
    return nullptr;
}


static void host_register_help(JC2_VMContext, const char* topic, const char* help_text) {
    jc::DynamicHelp[topic] = help_text;
}

static void host_register_function_help(JC2_VMContext, const char* name, const char* signature, const char* desc, const char* example) {
    jc::HelpRouter::addFunctionHelp(name, signature, desc, example);
}

static void host_register_function(JC2_VMContext, JC2_ModuleHandle mod, const char* name, JC2_NativeFunc fn, int required_count, const char** param_names, int param_count, const char* rest_name, const char** kwarg_names, int kwarg_count, const char* kwargs_name, int kwarg_default_count, const char* return_type, void* user_data) {
    (void)return_type;  // 返回类型仅供 LSP 离线收集，运行时类型检查用不到
    ModuleLoadContext* mctx = static_cast<ModuleLoadContext*>(mod);

    NativeCallable callable = [fn, user_data](const std::vector<Value>& args) -> Value {
        size_t old_size = nativeTempRefs.size();
        std::vector<JC2_ValueHandle> c_args(args.size());
        for (size_t i = 0; i < args.size(); ++i) c_args[i] = args[i].as_bits;

        try {
            JC2_ValueHandle res = fn(VM::activeVM, static_cast<int>(args.size()), c_args.data(), user_data);
            Value ret = from_handle(res);
            nativeTempRefs.resize(old_size);
            return ret;
        } catch (...) {
            nativeTempRefs.resize(old_size);
            throw; // 拦截 C++ 异常，交由 VM 处理
        }
    };

    (*mctx->builtins)[name] = callable;

    std::set<int> aritySet;
    if (!rest_name || !rest_name[0]) {
        int max_arity = param_count > 0 ? param_count : required_count;
        for (int i = required_count; i <= max_arity; ++i) {
            aritySet.insert(i);
        }
    }
    (*mctx->arity)[name] = aritySet;

    if (param_count > 0) {
        std::vector<std::string> pnames;
        for (int i = 0; i < param_count; ++i) pnames.push_back(param_names[i]);
        (*mctx->paramNames)[name] = pnames;
    }
    if (rest_name && rest_name[0]) (*mctx->restName)[name] = rest_name;
    if (kwarg_count > 0) {
        std::vector<std::string> knames;
        for (int i = 0; i < kwarg_count; ++i) knames.push_back(kwarg_names[i]);
        (*mctx->kwargNames)[name] = knames;
    }
    if (kwargs_name && kwargs_name[0]) (*mctx->kwargsName)[name] = kwargs_name;
    (*mctx->kwargDefaultCount)[name] = kwarg_default_count;
}

static void host_register_int(JC2_VMContext, JC2_ModuleHandle mod, const char* name, int32_t val) {
    ModuleLoadContext* mctx = static_cast<ModuleLoadContext*>(mod);
    (*mctx->env)[name] = Value(val);
}

static void host_register_float(JC2_VMContext, JC2_ModuleHandle mod, const char* name, double val) {
    ModuleLoadContext* mctx = static_cast<ModuleLoadContext*>(mod);
    (*mctx->env)[name] = Value(val);
}

static void host_register_string(JC2_VMContext, JC2_ModuleHandle mod, const char* name, const char* val) {
    ModuleLoadContext* mctx = static_cast<ModuleLoadContext*>(mod);
    (*mctx->env)[name] = Value(std::string(val));
}

static void host_register_value(JC2_VMContext, JC2_ModuleHandle mod, const char* name, JC2_ValueHandle val) {
    ModuleLoadContext* mctx = static_cast<ModuleLoadContext*>(mod);
    (*mctx->env)[name] = from_handle(val);
}

static void host_throw_error(JC2_VMContext, const char* msg) {
    JC2_THROW(RuntimeError, msg);
}

static void host_throw_error_class(JC2_VMContext, JC2_ValueHandle clsHandle, const char* msg) {
    Value c = from_handle(clsHandle);
    jc::ObjClass* clsp = c.isClass() ? static_cast<jc::ObjClass*>(c.asObj()) : nullptr;
    throw jc::Jc2Error(clsp, clsp ? clsp->name.c_str() : "Exception", msg ? msg : "");
}

static JC2_ValueHandle host_make_list(JC2_VMContext) {
    ObjList* list = GcHeap::get().allocate<ObjList>();
    return protect(Value(list));
}

static void host_list_push(JC2_VMContext, JC2_ValueHandle list, JC2_ValueHandle val) {
    Value l = from_handle(list);
    if (l.isObjType(ObjType::LIST)) {
        static_cast<ObjList*>(l.asObj())->vec.push_back(from_handle(val));
    }
}

static size_t host_list_size(JC2_VMContext, JC2_ValueHandle list) {
    Value l = from_handle(list);
    if (l.isObjType(ObjType::LIST)) {
        return static_cast<ObjList*>(l.asObj())->vec.size();
    }
    return 0;
}

static JC2_ValueHandle host_list_get(JC2_VMContext, JC2_ValueHandle list, size_t index) {
    Value l = from_handle(list);
    if (l.isObjType(ObjType::LIST)) {
        auto& vec = static_cast<ObjList*>(l.asObj())->vec;
        if (index < vec.size()) return protect(vec[index]);
    }
    return Value::none().as_bits;
}

static void host_list_set(JC2_VMContext, JC2_ValueHandle list, size_t index, JC2_ValueHandle val) {
    Value l = from_handle(list);
    if (l.isObjType(ObjType::LIST)) {
        auto& vec = static_cast<ObjList*>(l.asObj())->vec;
        if (index < vec.size()) vec[index] = from_handle(val);
    }
}

static bool host_is_list(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::LIST);
}

static JC2_ValueHandle host_make_dict(JC2_VMContext) {
    ObjDict* dict = GcHeap::get().allocate<ObjDict>();
    return protect(Value(dict));
}

static void host_dict_set(JC2_VMContext, JC2_ValueHandle dict, JC2_ValueHandle key, JC2_ValueHandle val) {
    Value d = from_handle(dict);
    if (d.isObjType(ObjType::DICT)) {
        static_cast<ObjDict*>(d.asObj())->set(from_handle(key), from_handle(val));
    }
}

static JC2_ValueHandle host_dict_get(JC2_VMContext, JC2_ValueHandle dict, JC2_ValueHandle key) {
    Value d = from_handle(dict);
    if (d.isObjType(ObjType::DICT)) {
        ObjDict* obj = static_cast<ObjDict*>(d.asObj());
        Value k = from_handle(key);
        auto it = obj->keyMap.find(k);
        if (it != obj->keyMap.end()) return protect(obj->values[it->second]);
    }
    return Value::none().as_bits;
}

static bool host_dict_has(JC2_VMContext, JC2_ValueHandle dict, JC2_ValueHandle key) {
    Value d = from_handle(dict);
    if (d.isObjType(ObjType::DICT)) {
        ObjDict* obj = static_cast<ObjDict*>(d.asObj());
        return obj->keyMap.find(from_handle(key)) != obj->keyMap.end();
    }
    return false;
}

static void host_dict_remove(JC2_VMContext, JC2_ValueHandle dict, JC2_ValueHandle key) {
    Value d = from_handle(dict);
    if (d.isObjType(ObjType::DICT)) {
        static_cast<ObjDict*>(d.asObj())->discard(from_handle(key));
    }
}

static size_t host_dict_size(JC2_VMContext, JC2_ValueHandle dict) {
    Value d = from_handle(dict);
    if (d.isObjType(ObjType::DICT)) {
        return static_cast<ObjDict*>(d.asObj())->liveSize();
    }
    return 0;
}

static bool host_is_dict(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::DICT);
}

static JC2_ValueHandle host_make_real_matrix(JC2_VMContext, int rows, int cols) {
    return protect(Value(RealMatrix(rows, cols)));
}

static double host_real_matrix_get(JC2_VMContext, JC2_ValueHandle mat, int row, int col) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::REAL_MATRIX)) {
        return static_cast<ObjRealMatrix*>(m.asObj())->mat(row, col);
    }
    return 0.0;
}

static void host_real_matrix_set(JC2_VMContext, JC2_ValueHandle mat, int row, int col, double val) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::REAL_MATRIX)) {
        static_cast<ObjRealMatrix*>(m.asObj())->mat(row, col) = val;
    }
}

static int host_real_matrix_rows(JC2_VMContext, JC2_ValueHandle mat) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::REAL_MATRIX)) {
        return static_cast<ObjRealMatrix*>(m.asObj())->mat.getRows();
    }
    return 0;
}

static int host_real_matrix_cols(JC2_VMContext, JC2_ValueHandle mat) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::REAL_MATRIX)) {
        return static_cast<ObjRealMatrix*>(m.asObj())->mat.getCols();
    }
    return 0;
}

static bool host_is_real_matrix(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::REAL_MATRIX);
}

static JC2_ValueHandle host_make_complex_matrix(JC2_VMContext, int rows, int cols) {
    return protect(Value(ComplexMatrix(rows, cols)));
}

static double host_complex_matrix_get_real(JC2_VMContext, JC2_ValueHandle mat, int row, int col) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::COMPLEX_MATRIX)) return static_cast<ObjComplexMatrix*>(m.asObj())->mat(row, col).real;
    return 0.0;
}

static double host_complex_matrix_get_imag(JC2_VMContext, JC2_ValueHandle mat, int row, int col) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::COMPLEX_MATRIX)) return static_cast<ObjComplexMatrix*>(m.asObj())->mat(row, col).imag;
    return 0.0;
}

static void host_complex_matrix_set(JC2_VMContext, JC2_ValueHandle mat, int row, int col, double r, double i) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::COMPLEX_MATRIX)) static_cast<ObjComplexMatrix*>(m.asObj())->mat(row, col) = Complex(r, i);
}

static int host_complex_matrix_rows(JC2_VMContext, JC2_ValueHandle mat) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::COMPLEX_MATRIX)) return static_cast<ObjComplexMatrix*>(m.asObj())->mat.getRows();
    return 0;
}

static int host_complex_matrix_cols(JC2_VMContext, JC2_ValueHandle mat) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::COMPLEX_MATRIX)) return static_cast<ObjComplexMatrix*>(m.asObj())->mat.getCols();
    return 0;
}

static bool host_is_complex_matrix(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::COMPLEX_MATRIX);
}

static bool host_is_sym_matrix(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::SYM_MATRIX);
}

static int host_sym_matrix_rows(JC2_VMContext, JC2_ValueHandle mat) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::SYM_MATRIX)) return static_cast<ObjSymMatrix*>(m.asObj())->mat.getRows();
    return 0;
}

static int host_sym_matrix_cols(JC2_VMContext, JC2_ValueHandle mat) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::SYM_MATRIX)) return static_cast<ObjSymMatrix*>(m.asObj())->mat.getCols();
    return 0;
}

static JC2_ValueHandle host_sym_matrix_get(JC2_VMContext, JC2_ValueHandle mat, int row, int col) {
    Value m = from_handle(mat);
    if (m.isObjType(ObjType::SYM_MATRIX)) {
        return protect(Value(static_cast<ObjSymMatrix*>(m.asObj())->mat(row, col)));
    }
    return protect(Value::none());
}

static bool host_is_symbolic(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isSymbolic();
}

static int host_symbolic_kind(JC2_VMContext, JC2_ValueHandle v) {
    Value value = from_handle(v);
    if (!value.isSymbolic()) return -1;
    switch (value.asSymbolic().ptr->getType()) {
        case SymType::NUM: return JC2_SYM_NUM;
        case SymType::VAR: return JC2_SYM_VAR;
        case SymType::CONST: return JC2_SYM_CONST;
        case SymType::ADD: return JC2_SYM_ADD;
        case SymType::MUL: return JC2_SYM_MUL;
        case SymType::POW: return JC2_SYM_POW;
        case SymType::FUNC: return JC2_SYM_FUNC;
    }
    return -1;
}

static SymNode* symbolic_node(JC2_ValueHandle v) {
    Value value = from_handle(v);
    return value.isSymbolic() ? value.asSymbolic().ptr : nullptr;
}

static int host_symbolic_child_count(JC2_VMContext, JC2_ValueHandle v) {
    SymNode* node = symbolic_node(v);
    if (!node) return 0;
    switch (node->getType()) {
        case SymType::ADD: return static_cast<int>(static_cast<SymAdd*>(node)->args.size());
        case SymType::MUL: return static_cast<int>(static_cast<SymMul*>(node)->args.size());
        case SymType::POW: return 2;
        case SymType::FUNC: return static_cast<int>(static_cast<SymFunc*>(node)->args.size());
        default: return 0;
    }
}

static JC2_ValueHandle host_symbolic_child(JC2_VMContext, JC2_ValueHandle v, int index) {
    SymNode* node = symbolic_node(v);
    if (!node || index < 0) return protect(Value::none());
    SymNode* child = nullptr;
    switch (node->getType()) {
        case SymType::ADD: {
            auto& args = static_cast<SymAdd*>(node)->args;
            if (index < static_cast<int>(args.size())) child = args[static_cast<size_t>(index)];
            break;
        }
        case SymType::MUL: {
            auto& args = static_cast<SymMul*>(node)->args;
            if (index < static_cast<int>(args.size())) child = args[static_cast<size_t>(index)];
            break;
        }
        case SymType::POW:
            child = index == 0 ? static_cast<SymPow*>(node)->base
                               : index == 1 ? static_cast<SymPow*>(node)->exp : nullptr;
            break;
        case SymType::FUNC: {
            auto& args = static_cast<SymFunc*>(node)->args;
            if (index < static_cast<int>(args.size())) child = args[static_cast<size_t>(index)];
            break;
        }
        default: break;
    }
    if (!child) return protect(Value::none());
    return protect(Value(SymExpr::fromInterned(child)));
}

static JC2_ValueHandle host_symbolic_number(JC2_VMContext, JC2_ValueHandle v) {
    SymNode* node = symbolic_node(v);
    if (!node || node->getType() != SymType::NUM) return protect(Value::none());
    const CASVal& value = static_cast<SymNum*>(node)->value;
    return protect(std::visit([](const auto& x) -> Value { return Value(x); }, value));
}

static const char* host_symbolic_name(JC2_VMContext, JC2_ValueHandle v, size_t* len) {
    SymNode* node = symbolic_node(v);
    if (!node) { if (len) *len = 0; return ""; }
    const std::string* name = nullptr;
    if (node->getType() == SymType::VAR) name = &static_cast<SymVar*>(node)->name;
    else if (node->getType() == SymType::FUNC) name = &static_cast<SymFunc*>(node)->name;
    if (!name) { if (len) *len = 0; return ""; }
    if (len) *len = name->size();
    return name->c_str();
}

static int host_symbolic_const_id(JC2_VMContext, JC2_ValueHandle v) {
    SymNode* node = symbolic_node(v);
    if (!node || node->getType() != SymType::CONST) return -1;
    return static_cast<int>(static_cast<SymConst*>(node)->id);
}

static void host_register_buffer_provider(JC2_VMContext, JC2_ValueHandle cls, JC2_BufferAcquireFn acquire) {
    Value value = from_handle(cls);
    if (!value.isClass()) return;
    static_cast<ObjClass*>(value.asObj())->bufferProvider = reinterpret_cast<void*>(acquire);
}

static int host_acquire_buffer(JC2_VMContext ctx, JC2_ValueHandle value, uint32_t requested, JC2_BufferView* out) {
    if (!out) return -1;
    *out = JC2_BufferView{};
    Value v = from_handle(value);
    ObjClass* cls = nullptr;
    if (v.isInstance()) cls = v.asInstance()->classDef;
    else if (v.isClass()) cls = static_cast<ObjClass*>(v.asObj());
    for (ObjClass* c = cls; c; c = c->parent) {
        if (c->bufferProvider) {
            auto acquire = reinterpret_cast<JC2_BufferAcquireFn>(c->bufferProvider);
            return acquire(value, requested, out);
        }
    }
    (void)ctx;
    return 0;
}

struct ServiceEntry {
    uint32_t version = 0;
    const void* service = nullptr;
};

static std::unordered_map<std::string, ServiceEntry> g_services;

static int host_register_service(JC2_VMContext, const char* name, uint32_t version, const void* service) {
    if (!name || !*name || !service) return -1;
    auto [it, inserted] = g_services.emplace(name, ServiceEntry{version, service});
    return inserted ? 0 : -1;
}

static const void* host_get_service(JC2_VMContext, const char* name, uint32_t min_version) {
    if (!name) return nullptr;
    auto it = g_services.find(name);
    if (it == g_services.end()) return nullptr;
    return (it->second.version >= min_version) ? it->second.service : nullptr;
}

static bool host_is_frozen(JC2_VMContext, JC2_ValueHandle value) {
    Value v = from_handle(value);
    if (v.isObjType(ObjType::INSTANCE)) return v.asInstance()->is_frozen;
    if (v.isObjType(ObjType::LIST)) return static_cast<ObjList*>(v.asObj())->is_frozen;
    if (v.isObjType(ObjType::DICT)) return static_cast<ObjDict*>(v.asObj())->is_frozen;
    if (v.isObjType(ObjType::SET)) return static_cast<ObjSet*>(v.asObj())->is_frozen;
    if (v.isObjType(ObjType::NAMESPACE)) return static_cast<ObjNamespace*>(v.asObj())->is_frozen;
    if (v.isClass()) return static_cast<ObjClass*>(v.asObj())->is_frozen;
    return false;
}

static void host_set_native_clone(JC2_VMContext, JC2_ValueHandle instance, void* (*clone)(void*)) {
    Value v = from_handle(instance);
    if (!v.isInstance()) return;
    v.asInstance()->c_nativeClone = clone;
}

static bool host_is_task(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isTask();
}

static TaskState* task_state_of(JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (!val.isTask()) return nullptr;
    return static_cast<TaskState*>(static_cast<ObjTask*>(val.asObj())->state);
}

static int host_task_state(JC2_VMContext, JC2_ValueHandle v) {
    TaskState* state = task_state_of(v);
    if (!state) return -1;
    if (state->failed) return JC2_TASK_FAILED;
    if (state->cancelled) return JC2_TASK_CANCELLED;
    if (state->done) return JC2_TASK_DONE;
    if (state->running) return JC2_TASK_RUNNING;
    if (!state->started) return JC2_TASK_PENDING;
    return JC2_TASK_SUSPENDED;
}

static const char* host_task_label(JC2_VMContext, JC2_ValueHandle v, size_t* out_len) {
    if (out_len) *out_len = 0;
    TaskState* state = task_state_of(v);
    if (!state) return nullptr;
    if (out_len) *out_len = state->label.size();
    return state->label.c_str();
}

static JC2_ValueHandle host_task_result(JC2_VMContext, JC2_ValueHandle v) {
    TaskState* state = task_state_of(v);
    if (!state) return Value::none().as_bits;
    return protect(state->result);
}

static JC2_ValueHandle host_task_error(JC2_VMContext, JC2_ValueHandle v) {
    TaskState* state = task_state_of(v);
    if (!state || !state->failed) return Value::none().as_bits;
    return protect(state->error);
}

static JC2_ValueHandle host_make_set(JC2_VMContext) {
    ObjSet* set = GcHeap::get().allocate<ObjSet>();
    return protect(Value(set));
}

static void host_set_add(JC2_VMContext, JC2_ValueHandle set, JC2_ValueHandle val) {
    Value s = from_handle(set);
    if (s.isObjType(ObjType::SET)) {
        static_cast<ObjSet*>(s.asObj())->add(from_handle(val));
    }
}

static void host_set_remove(JC2_VMContext, JC2_ValueHandle set, JC2_ValueHandle val) {
    Value s = from_handle(set);
    if (s.isObjType(ObjType::SET)) {
        static_cast<ObjSet*>(s.asObj())->discard(from_handle(val));
    }
}

static bool host_set_has(JC2_VMContext, JC2_ValueHandle set, JC2_ValueHandle val) {
    Value s = from_handle(set);
    if (s.isObjType(ObjType::SET)) {
        ObjSet* obj = static_cast<ObjSet*>(s.asObj());
        return obj->keys.find(from_handle(val)) != obj->keys.end();
    }
    return false;
}

static size_t host_set_size(JC2_VMContext, JC2_ValueHandle set) {
    Value s = from_handle(set);
    if (s.isObjType(ObjType::SET)) {
        return static_cast<ObjSet*>(s.asObj())->liveSize();
    }
    return 0;
}

static JC2_ValueHandle host_set_elements(JC2_VMContext, JC2_ValueHandle set) {
    Value s = from_handle(set);
    if (s.isObjType(ObjType::SET)) {
        ObjList* list = GcHeap::get().allocate<ObjList>();
        for (const auto& val : static_cast<ObjSet*>(s.asObj())->entries()) {
            list->vec.push_back(val);
        }
        return protect(Value(list));
    }
    return Value::none().as_bits;
}

static bool host_is_set(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::SET);
}

static JC2_ValueHandle host_make_bigint(JC2_VMContext, const char* str) {
    try { return protect(Value(BigInt(std::string(str)))); }
    catch (...) { return Value::none().as_bits; }
}

static const char* host_bigint_to_string(JC2_VMContext, JC2_ValueHandle v, size_t* out_len) {
    Value val = from_handle(v);
    if (val.isBigInt()) {
        ObjString* s = internString(val.asBigInt().toString());
        if (out_len) *out_len = s->str.length();
        return s->str.c_str();
    }
    return nullptr;
}

static bool host_is_bigint(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isBigInt();
}

static JC2_ValueHandle host_make_fraction(JC2_VMContext, JC2_ValueHandle num, JC2_ValueHandle den) {
    try {
        return protect(Value(Fraction(from_handle(num).asBigInt(), from_handle(den).asBigInt())));
    } catch (...) { return Value::none().as_bits; }
}

static JC2_ValueHandle host_fraction_get_num(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isObjType(ObjType::FRACTION)) return protect(Value(static_cast<ObjFraction*>(val.asObj())->frac.getNum()));
    return Value::none().as_bits;
}

static JC2_ValueHandle host_fraction_get_den(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isObjType(ObjType::FRACTION)) return protect(Value(static_cast<ObjFraction*>(val.asObj())->frac.getDen()));
    return Value::none().as_bits;
}

static bool host_is_fraction(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::FRACTION);
}

static JC2_ValueHandle host_make_namespace(JC2_VMContext, const char* name) {
    ObjNamespace* ns = GcHeap::get().allocate<ObjNamespace>();
    ns->name = name;
    return protect(Value(ns));
}

static void host_namespace_set(JC2_VMContext, JC2_ValueHandle ns, const char* key, JC2_ValueHandle val) {
    Value n = from_handle(ns);
    if (n.isObjType(ObjType::NAMESPACE)) {
        ObjNamespace* obj = static_cast<ObjNamespace*>(n.asObj());
        if (!obj->is_frozen) {
            NamespaceField field;
            field.upval = GcHeap::get().allocate<ObjUpVal>();
            field.upval->closed = from_handle(val);
            field.upval->location = &field.upval->closed;
            field.isConst = false;
            obj->fields[key] = field;
        }
    }
}

static JC2_ValueHandle host_namespace_get(JC2_VMContext, JC2_ValueHandle ns, const char* key) {
    Value n = from_handle(ns);
    if (n.isObjType(ObjType::NAMESPACE)) {
        ObjNamespace* obj = static_cast<ObjNamespace*>(n.asObj());
        auto it = obj->fields.find(key);
        if (it != obj->fields.end() && it->second.upval && it->second.upval->location) {
            return protect(*(it->second.upval->location));
        }
    }
    return Value::none().as_bits;
}

static bool host_is_namespace(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isObjType(ObjType::NAMESPACE);
}

static JC2_ValueHandle host_make_slice(JC2_VMContext, int start, int end, int step) {
    ObjSlice* slice = GcHeap::get().allocate<ObjSlice>();
    slice->start = start;
    slice->end = end;
    slice->step = step;
    return protect(Value(slice));
}

static int host_slice_get_start(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isSlice()) return val.asSlice()->start;
    return ObjSlice::SLICE_NONE;
}

static int host_slice_get_end(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isSlice()) return val.asSlice()->end;
    return ObjSlice::SLICE_NONE;
}

static int host_slice_get_step(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isSlice()) return val.asSlice()->step;
    return ObjSlice::SLICE_NONE;
}

static bool host_is_slice(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isSlice();
}

static void host_set_class_parent(JC2_VMContext, JC2_ValueHandle cls, JC2_ValueHandle parent) {
    Value c = from_handle(cls);
    Value p = from_handle(parent);
    if (c.isClass() && p.isClass()) {
        static_cast<ObjClass*>(c.asObj())->parent = static_cast<ObjClass*>(p.asObj());
    }
}

static JC2_ValueHandle host_get_class(JC2_VMContext, JC2_ValueHandle inst) {
    Value i = from_handle(inst);
    if (i.isInstance()) {
        ObjClass* cls = i.asInstance()->classDef;
        if (cls) return protect(Value(cls));
    }
    return Value::none().as_bits;
}

static void host_set_class_allocator(JC2_VMContext, JC2_ValueHandle cls, JC2_NativeFunc fn, void* user_data) {
    Value c = from_handle(cls);
    if (c.isClass()) {
        ObjClass* objCls = static_cast<ObjClass*>(c.asObj());
        objCls->native_allocator = [fn, user_data](const std::vector<Value>& args) -> Value {
            size_t old_size = nativeTempRefs.size();
            std::vector<JC2_ValueHandle> c_args;
            c_args.reserve(args.size());
            for (size_t i = 0; i < args.size(); ++i) c_args.push_back(args[i].as_bits);
            try {
                JC2_ValueHandle res = fn(VM::activeVM, static_cast<int>(c_args.size()), c_args.data(), user_data);
                Value ret = from_handle(res);
                nativeTempRefs.resize(old_size);
                return ret;
            } catch (...) {
                nativeTempRefs.resize(old_size);
                throw;
            }
        };
    }
}

static JC2_ValueHandle host_instance_get_field(JC2_VMContext, JC2_ValueHandle inst, const char* name) {
    std::string keyStr(name);
    if (jc::isReservedInternalName(keyStr)) {
        JC2_THROW(RuntimeError, "Cannot access private or lifecycle properties dynamically.");
    }
    Value i = from_handle(inst);
    if (i.isInstance()) {
        ObjInstance* obj = i.asInstance();
        auto it = obj->properties.find(name);
        if (it != obj->properties.end()) {
            return protect(it->second.val);
        }
    }
    return Value::none().as_bits;
}

static void host_instance_set_field(JC2_VMContext, JC2_ValueHandle inst, const char* name, JC2_ValueHandle val) {
    std::string keyStr(name);
    if (jc::isReservedInternalName(keyStr)) {
        JC2_THROW(RuntimeError, "Cannot access private or lifecycle properties dynamically.");
    }
    Value i = from_handle(inst);
    if (i.isInstance()) {
        ObjInstance* obj = i.asInstance();
        obj->properties[name] = {from_handle(val), false, false};
    }
}

static void host_freeze_object(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    if (val.isObj()) {
        Obj* obj = val.asObj();
        switch (obj->type) {
            case ObjType::INSTANCE: static_cast<ObjInstance*>(obj)->is_frozen = true; break;
            case ObjType::LIST: static_cast<ObjList*>(obj)->is_frozen = true; break;
            case ObjType::DICT: static_cast<ObjDict*>(obj)->is_frozen = true; break;
            case ObjType::SET: static_cast<ObjSet*>(obj)->is_frozen = true; break;
            case ObjType::NAMESPACE: static_cast<ObjNamespace*>(obj)->is_frozen = true; break;
            default: break;
        }
    }
}

static JC2_ValueHandle host_dict_keys(JC2_VMContext, JC2_ValueHandle dict) {
    Value d = from_handle(dict);
    if (d.isObjType(ObjType::DICT)) {
        ObjList* list = GcHeap::get().allocate<ObjList>();
        for (const auto& kv : static_cast<ObjDict*>(d.asObj())->entries()) {
            list->vec.push_back(kv.first);
        }
        return protect(Value(list));
    }
    return Value::none().as_bits;
}

static JC2_ValueHandle host_get_global(JC2_VMContext, const char* name) {
    if (!VM::activeVM) return Value::none().as_bits;
    auto globals = VM::activeVM->getGlobals();
    auto it = globals.find(name);
    if (it != globals.end()) {
        return protect(it->second);
    }
    Value builtinVal = VM::activeVM->getBuiltinClosure(name);
    if (!builtinVal.isNone()) {
        return protect(builtinVal);
    }
    builtinVal = VM::activeVM->getBuiltinValue(name);
    if (!builtinVal.isNone()) {
        return protect(builtinVal);
    }
    return Value::none().as_bits;
}

static JC2_ValueHandle host_to_string(JC2_VMContext, JC2_ValueHandle v) {
    Value val = from_handle(v);
    std::ostringstream oss;
    oss << val;
    return protect(Value(std::string(oss.str())));
}

static JC2_ValueHandle host_resolve_path(JC2_VMContext, const char* path) {
    return protect(Value(jc::helpers::safeResolvePath(path)));
}

// ★ 边界：扩展宿主接口没有“挂起/恢复”协议（JC2_NativeFunc 一次调用返回即结束），
//   因此从扩展回调脚本是同步的：脚本在回调里让出无法恢复。需要可挂起的调用必须扩展
//   HostAPI 增加调用协议，而不是在此处打补丁。
static JC2_ValueHandle host_call_function(JC2_VMContext, JC2_ValueHandle func, int argc, JC2_ValueHandle* argv) {
    Value f = from_handle(func);
    if (!f.isFunctionClosure()) return Value::none().as_bits;
    std::vector<Value> args(argc);
    for (int i = 0; i < argc; ++i) args[i] = from_handle(argv[i]);
    return protect(jc::helpers::safeCallFunction(static_cast<ObjClosure*>(f.asObj()), args));
}

static bool host_is_function(JC2_VMContext, JC2_ValueHandle v) {
    return from_handle(v).isFunctionClosure();
}

static const JC2_HostAPI host_api = {
    JC2_EXT_MAGIC,
    JC2_EXT_VERSION,
    host_make_none,
    host_make_bool,
    host_make_int,
    host_make_float,
    host_make_string,
    host_make_complex,
    host_is_none,
    host_is_bool,
    host_is_int,
    host_is_float,
    host_is_string,
    host_is_complex,
    host_is_instance,
    host_is_type,
    host_as_bool,
    host_as_int,
    host_as_float,
    host_as_string,
    host_complex_get_real,
    host_complex_get_imag,
    host_make_class,
    host_make_instance,
    host_bind_method,
    host_set_native_data,
    host_get_native_data,
    host_register_help,
    host_register_function_help,
    host_register_function,
    host_register_int,
    host_register_float,
    host_register_string,
    host_register_value,
    host_throw_error,
    host_make_list,
    host_list_push,
    host_list_size,
    host_list_get,
    host_list_set,
    host_is_list,
    host_make_dict,
    host_dict_set,
    host_dict_get,
    host_dict_has,
    host_dict_remove,
    host_dict_size,
    host_is_dict,
    host_dict_keys,
    host_get_global,
    host_to_string,
    host_resolve_path,
    host_make_real_matrix,
    host_real_matrix_get,
    host_real_matrix_set,
    host_real_matrix_rows,
    host_real_matrix_cols,
    host_is_real_matrix,
    host_make_complex_matrix,
    host_complex_matrix_get_real,
    host_complex_matrix_get_imag,
    host_complex_matrix_set,
    host_complex_matrix_rows,
    host_complex_matrix_cols,
    host_is_complex_matrix,
    host_make_set,
    host_set_add,
    host_set_remove,
    host_set_has,
    host_set_size,
    host_set_elements,
    host_is_set,
    host_call_function,
    host_is_function,
    host_make_bigint,
    host_bigint_to_string,
    host_is_bigint,
    host_make_fraction,
    host_fraction_get_num,
    host_fraction_get_den,
    host_is_fraction,
    host_make_namespace,
    host_namespace_set,
    host_namespace_get,
    host_is_namespace,
    host_make_slice,
    host_slice_get_start,
    host_slice_get_end,
    host_slice_get_step,
    host_is_slice,
    host_get_type,
    host_type_name,
    host_type_union,
    host_type_intersect,
    host_check_type,
    host_set_class_parent,
    host_get_class,
    host_set_class_allocator,
    host_instance_get_field,
    host_instance_set_field,
    host_freeze_object,
    host_throw_error_class,
    host_is_sym_matrix,
    host_sym_matrix_rows,
    host_sym_matrix_cols,
    host_sym_matrix_get,
    host_is_symbolic,
    host_symbolic_kind,
    host_symbolic_child_count,
    host_symbolic_child,
    host_symbolic_number,
    host_symbolic_name,
    host_symbolic_const_id,
    host_register_buffer_provider,
    host_acquire_buffer,
    host_register_service,
    host_get_service,
    host_is_frozen,
    host_set_native_clone,
    host_is_task,
    host_task_state,
    host_task_label,
    host_task_result,
    host_task_error,
    host_is_uninit
};

const JC2_HostAPI* get_host_api() {
    return &host_api;
}

} // namespace jc
