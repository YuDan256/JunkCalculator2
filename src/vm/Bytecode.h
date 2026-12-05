#ifndef JC2_BYTECODE_H
#define JC2_BYTECODE_H

#include "../memory/Value.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <iostream>
#include <iomanip>
#include <unordered_map>

namespace jc {

// ★ 保留成员名：字段默认值初始化器。
// 每个类/trait 各自持有一份，实例化时按「祖先类 → 本类、trait 声明顺序」全部执行，
// 因此不能用按名复制会互相覆盖的 "<init>"（见 IRBuilder 中该方法的合成处）。
// 必须用 <...> 包裹：jc::isReservedInternalName 以 `<` 开头、`>` 结尾判定内部名，
// 这样它（a）不会被用户声明或引用抢占，（b）不会出现在 vars()/反射等用户可见列表里。
inline constexpr const char* JC2_FIELD_INIT_NAME = "<fieldinit>";
inline constexpr const char* JC2_FIELD_CHECK_NAME = "<fieldcheck>";
// ★ 保留成员名：用户定义的构造函数（编译期由 "init" 映射而来）
inline constexpr const char* JC2_USER_INIT_NAME = "<init>";

// ============================================================================
// 寄存器虚拟机操作码 (Register VM OpCodes)
// ============================================================================
enum class OpCode : uint8_t {
    // 寄存器与常量加载
    MOVE,           // R(A) := R(B)
    LOADK,          // R(A) := Kst(Bx) [Ext]
    EXTRAARG,       // 扩展参数 Ax (24-bit)，紧跟在需要扩展的指令后
    LOAD_NONE,       // R(A) := none
    LOAD_BOOL,      // R(A) := (bool)B
    
    // 全局变量与上值
    GET_GLOBAL,     // R(A) := Globals[Bx] [Ext]
    SET_GLOBAL,     // Globals[Bx] := R(A) [Ext]
    SET_GLOBAL_REF, // Globals[Bx] := ref R(A) [Ext]
    DEFINE_CONST_GLOBAL, // Globals[Bx] := const R(A) [Ext]
    GET_UPVAL,      // R(A) := UpValue[B] [Ext]
    SET_UPVAL,      // UpValue[B] := R(A) [Ext]
    DELETE_GLOBAL,  // Delete Globals[Bx] [Ext]
    IS_UNINIT,      // R(A) := is_uninit(R(B))
    CHECK_INIT,     // R(A) := R(B); throw if R(B) is uninit; C = name constant index + 1

    // 算术与逻辑运算 (支持 K-Bit: B 和 C 可以是寄存器或常量)
    ADD,            // R(A) := RK(B) + RK(C)
    SUB,            // R(A) := RK(B) - RK(C)
    MUL,            // R(A) := RK(B) * RK(C)
    DIV,            // R(A) := RK(B) / RK(C)
    IDIV,           // R(A) := RK(B) ~/ RK(C)
    MOD,            // R(A) := RK(B) % RK(C)
    POW,            // R(A) := RK(B) ^ RK(C)
    LDIV,           // R(A) := RK(B) \ RK(C)
    BAND,           // R(A) := RK(B) & RK(C)
    BOR,            // R(A) := RK(B) | RK(C)
    BXOR,           // R(A) := RK(B) ^^ RK(C)
    SHL,            // R(A) := RK(B) << RK(C)
    SHR,            // R(A) := RK(B) >> RK(C)
    
    // 一元运算
    UNM,            // R(A) := -R(B)
    NOT,            // R(A) := !R(B)
    BNOT,           // R(A) := ~R(B)
    TO_BOOL,        // R(A) := !!R(B)

    // 比较与跳转
    EQ,             // R(A) := RK(B) == RK(C)
    NEQ,            // R(A) := RK(B) != RK(C)
    LT,             // R(A) := RK(B) <  RK(C)
    LE,             // R(A) := RK(B) <= RK(C)
    GT,             // R(A) := RK(B) >  RK(C)
    GE,             // R(A) := RK(B) >= RK(C)
    IS,             // R(A) := RK(B) is RK(C)
    
    JMP,            // PC += sAx (24-bit 超大范围跳转)
    JMP_TRUE,       // if (R(A) truthy) PC += sBx
    JMP_FALSE,      // if (!R(A) truthy) PC += sBx

    // 函数调用与返回
    CALL,           // R(A) := Call(callee = R(B), args = R(B+1)...R(B+C)) [Ext A, B, C]
    TAIL_CALL,      // 尾调用 [Ext A, B, C]
    RETURN,         // return R(A)
    YIELD,          // R(A) := resume value; suspend R(B)
    SPAWN,          // R(A) := Task(closure = R(B))
    CLOSURE,        // R(A) := Closure(fnIdx = Bx) [Ext]

    // 引用参数
    GET_REF_PARAM,  // R(A) := RefParam[Bx] [Ext]
    SET_REF_PARAM,  // RefParam[Bx] := R(A) [Ext]
    PASS_REFS,      // pass_refs(sigIdx = Bx) [Ext]

    // 面向对象与属性
    GET_PROP,       // R(A) := R(B)[icIdx = C] [Ext A, B, C]
    GET_PRIVATE,    // R(A) := R(B).private[icIdx = C] [Ext A, B, C]
    TRY_GET_PROP,   // R(A), R(A+1) := try_get(R(B), icIdx = C) [Ext A, B, C]
    SET_PROP,       // R(A)[icIdx = B] := R(C) [Ext A, B, C]
    SET_PRIVATE,    // R(A).private[icIdx = B] := R(C) [Ext A, B, C]
    DEFINE_PRIVATE, // R(A).private[icIdx = B] := R(C) [Ext A, B, C]
    DEFINE_PRIVATE_CONST, // R(A).private[icIdx = B] := const R(C) [Ext A, B, C]
    DEFINE_PROP,    // R(A)[icIdx = B] := R(C) [Ext A, B, C]
    DEFINE_PROP_CONST, // R(A)[icIdx = B] := const R(C) [Ext A, B, C]
    INVOKE,         // R(A) := Invoke(obj = R(A), args = R(A+1)...R(A+B), icIdx = C) [Ext A, B, C]
    TAIL_INVOKE,    // [Ext A, B, C]
    INVOKE_PRIVATE, // R(A) := InvokePrivate(obj = R(A), args = R(A+1)...R(A+B), icIdx = C) [Ext A, B, C]
    TAIL_INVOKE_PRIVATE, // [Ext A, B, C]
    INVOKE_FALLBACK,// R(A) := InvokeFallback(obj = R(A), args = R(A+1)...R(A+B), fallback = R(A+B+1), icIdx = C) [Ext A, B, C]
    TAIL_INVOKE_FALLBACK, // [Ext A, B, C]
    GET_SUPER,      // R(A) := super(self = R(B), nameIdx = C) [Ext A, B, C]
    SUPER_INVOKE,   // R(A) := SuperInvoke(self = R(A), args = R(A+1)...R(A+B), nameIdx = C) [Ext A, B, C]
    TAIL_SUPER_INVOKE, // [Ext A, B, C]
    GET_SELF,       // R(A) := self
    GET_CURRENT_CLOSURE, // R(A) := current_closure
    CLASS,          // R(A) := Class(nameIdx = Bx) [Ext]
    TRAIT,          // R(A) := Trait(nameIdx = Bx) [Ext]
    METHOD,         // R(A).Method(nameIdx = B) := R(C) [Ext]
    METHOD_PRIVATE, // R(A).PrivateMethod(nameIdx = B) := R(C) [Ext]
    METHOD_CONST,   // R(A).ConstMethod(nameIdx = B) := R(C) [Ext]
    METHOD_PRIVATE_CONST, // R(A).PrivateConstMethod(nameIdx = B) := R(C) [Ext]
    METHOD_ABSTRACT, // R(A).AbstractMethod(nameIdx = B) := R(C) [Ext]
    METHOD_ABSTRACT_PRIVATE, // R(A).AbstractPrivateMethod(nameIdx = B) := R(C) [Ext]
    INHERIT,        // R(A) inherits R(B)
    WITH_TRAIT,     // R(A) with R(B)（组合 trait）
    FREEZE_CLASS,   // R(A).is_frozen := true

    // 容器构建与操作
    BUILD_LIST,     // R(A) := List(R(B) ... R(B+C-1)) [Ext B, C]
    BUILD_DICT,     // R(A) := Dict(R(B) ... R(B+C-1)) [Ext B, C]
    DICT_REST,      // R(A) := dict_rest(R(B), exclude_keys = R(C)) [Ext C]
    BUILD_SET,      // R(A) := Set(R(B) ... R(B+C-1)) [Ext B, C]
    BUILD_MATRIX,   // R(A) := Matrix(elements = R(B)..., shapeIdx = C) [Ext A, B, C]
    BUILD_NAMESPACE,
    NAMESPACE_BEGIN,// R(A) := Namespace(nameIdx = B, count = C). Triplets (key, slot, isConst) start at R(A+1) [Ext A, B, C]
    LIST_INIT,      // R(A) := []
    LIST_APPEND,    // R(A).append(R(B))
    MATRIX_COMP_INIT,   // R(A) := matrix comprehension accumulator (empty list)
    MATRIX_COMP_APPEND, // R(A).append(toMatrix(R(B)))
    MATRIX_COMP_END,    // R(A) := hcat(R(A))
    SET_INIT,       // R(A) := @{}
    SET_APPEND,     // R(A).add(R(B))
    DICT_INIT,      // R(A) := {}
    DICT_APPEND,    // R(A)[R(B)] = R(C)
    INDEX_GET,      // R(A) := R(B)[R(B+1)...R(B+C)] [Ext A, B, C]
    INDEX_SET,      // R(A)[R(A+1)...R(A+C)] := R(A+C+1) [Ext A, C]
    BUILD_SLICE,    // R(A) := slice(start=R(B), end=R(B+1), step=R(B+2)) [Ext B]
    MAKE_SPREAD,    // R(A) := ObjSpread(R(B), isKeyword = C) [Ext B]

    // 字符串操作
    STRINGIFY,      // R(A) := str(R(B))
    CONCAT_STRINGS, // R(A) := concat(R(B) ... R(B+C-1)) [Ext B, C]
    FORMAT_STRING,  // R(A) := format(R(B), Kst(C))

    SET_KW_ARGC,    // Set kw_argc for the next call instruction [Ext Ax]

    // 异常处理
    TRY_BEGIN,      // Push Try Handler (catch PC = PC + sBx, errReg = A)
    TRY_END,        // Pop Try Handler
    THROW,          // Throw R(A)
    THROW_TYPED,    // Throw wrapException(type = Kst(Bx), value = R(A)) [Ext A, Bx]

    // 迭代器与包含
    ITER_INIT,      // R(A) := Iter(R(B), destruct = C)
    ITER_NEXT,      // R(A) := Next(R(B)). Returns uninit if exhausted.
    IN,             // R(A) := R(B) in R(C)
    IS_SUBSET,      // R(A) := R(B) <: R(C)（子集：支持 dunder/type/set）

    // 模块导入
    IMPORT,         // R(A) := import(R(B))
    INCLUDE,         // include R(B) into current namespace; R(A) := none

    DEFER,          // defer(closure = R(A))
    RUN_DEFERS,     // run_defers(count = A)

    // 类型与断言
    ASSERT_PARAM_TYPE,  // assert_param(R(A), paramIdx = B, nameKst = C) [Ext B, C]
    ASSERT_RETURN_TYPE, // assert_return(R(A)) [Ext]
    ASSERT_TYPE,        // assert_type(R(A), typeObj = R(B), nameKst = C) [Ext B, C]
    MATCH_TYPE,         // R(A) := match_type(R(B), typeObj = R(C)) [Ext]
    MATCH_SHAPE,        // R(A) := match_shape(R(B), shapeIdx = C) [Ext]
    MATCH_INIT,         // R(A) := match_init(R(B)) [Ext]
    CMP,               // R(A) := sign(RK(B) <=> RK(C))
};

inline std::string opCodeToString(OpCode op) {
    switch (op) {
        case OpCode::MOVE: return "MOVE";
        case OpCode::LOADK: return "LOADK";
        case OpCode::EXTRAARG: return "EXTRAARG";
        case OpCode::LOAD_NONE: return "LOAD_NONE";
        case OpCode::LOAD_BOOL: return "LOAD_BOOL";
        case OpCode::GET_GLOBAL: return "GET_GLOBAL";
        case OpCode::SET_GLOBAL: return "SET_GLOBAL";
        case OpCode::SET_GLOBAL_REF: return "SET_GLOBAL_REF";
        case OpCode::DEFINE_CONST_GLOBAL: return "DEFINE_CONST_GLOBAL";
        case OpCode::GET_UPVAL: return "GET_UPVAL";
        case OpCode::SET_UPVAL: return "SET_UPVAL";
        case OpCode::DELETE_GLOBAL: return "DELETE_GLOBAL";
        case OpCode::IS_UNINIT: return "IS_UNINIT";
        case OpCode::CHECK_INIT: return "CHECK_INIT";
        case OpCode::ADD: return "ADD";
        case OpCode::SUB: return "SUB";
        case OpCode::MUL: return "MUL";
        case OpCode::DIV: return "DIV";
        case OpCode::IDIV: return "IDIV";
        case OpCode::MOD: return "MOD";
        case OpCode::POW: return "POW";
        case OpCode::LDIV: return "LDIV";
        case OpCode::BAND: return "BAND";
        case OpCode::BOR: return "BOR";
        case OpCode::BXOR: return "BXOR";
        case OpCode::SHL: return "SHL";
        case OpCode::SHR: return "SHR";
        case OpCode::UNM: return "UNM";
        case OpCode::NOT: return "NOT";
        case OpCode::BNOT: return "BNOT";
        case OpCode::TO_BOOL: return "TO_BOOL";
        case OpCode::EQ: return "EQ";
        case OpCode::NEQ: return "NEQ";
        case OpCode::LT: return "LT";
        case OpCode::LE: return "LE";
        case OpCode::GT: return "GT";
        case OpCode::GE: return "GE";
        case OpCode::IS: return "IS";
        case OpCode::JMP: return "JMP";
        case OpCode::JMP_TRUE: return "JMP_TRUE";
        case OpCode::JMP_FALSE: return "JMP_FALSE";
        case OpCode::CALL: return "CALL";
        case OpCode::TAIL_CALL: return "TAIL_CALL";
        case OpCode::RETURN: return "RETURN";
        case OpCode::YIELD: return "YIELD";


        case OpCode::SPAWN: return "SPAWN";
        case OpCode::CLOSURE: return "CLOSURE";
        case OpCode::GET_REF_PARAM: return "GET_REF_PARAM";
        case OpCode::SET_REF_PARAM: return "SET_REF_PARAM";
        case OpCode::PASS_REFS: return "PASS_REFS";
        case OpCode::GET_PROP: return "GET_PROP";
        case OpCode::GET_PRIVATE: return "GET_PRIVATE";
        case OpCode::TRY_GET_PROP: return "TRY_GET_PROP";
        case OpCode::SET_PROP: return "SET_PROP";
        case OpCode::SET_PRIVATE: return "SET_PRIVATE";
        case OpCode::DEFINE_PRIVATE: return "DEFINE_PRIVATE";
        case OpCode::DEFINE_PRIVATE_CONST: return "DEFINE_PRIVATE_CONST";
        case OpCode::DEFINE_PROP: return "DEFINE_PROP";
        case OpCode::DEFINE_PROP_CONST: return "DEFINE_PROP_CONST";
        case OpCode::INVOKE: return "INVOKE";
        case OpCode::TAIL_INVOKE: return "TAIL_INVOKE";
        case OpCode::INVOKE_PRIVATE: return "INVOKE_PRIVATE";
        case OpCode::TAIL_INVOKE_PRIVATE: return "TAIL_INVOKE_PRIVATE";
        case OpCode::INVOKE_FALLBACK: return "INVOKE_FALLBACK";
        case OpCode::TAIL_INVOKE_FALLBACK: return "TAIL_INVOKE_FALLBACK";
        case OpCode::GET_SUPER: return "GET_SUPER";
        case OpCode::SUPER_INVOKE: return "SUPER_INVOKE";
        case OpCode::TAIL_SUPER_INVOKE: return "TAIL_SUPER_INVOKE";
        case OpCode::GET_SELF: return "GET_SELF";
        case OpCode::GET_CURRENT_CLOSURE: return "GET_CURRENT_CLOSURE";
        case OpCode::CLASS: return "CLASS";
        case OpCode::TRAIT: return "TRAIT";
        case OpCode::METHOD: return "METHOD";
        case OpCode::METHOD_PRIVATE: return "METHOD_PRIVATE";
        case OpCode::METHOD_CONST: return "METHOD_CONST";
        case OpCode::METHOD_PRIVATE_CONST: return "METHOD_PRIVATE_CONST";
        case OpCode::METHOD_ABSTRACT: return "METHOD_ABSTRACT";
        case OpCode::METHOD_ABSTRACT_PRIVATE: return "METHOD_ABSTRACT_PRIVATE";
        case OpCode::INHERIT: return "INHERIT";
        case OpCode::WITH_TRAIT: return "WITH_TRAIT";
        case OpCode::FREEZE_CLASS: return "FREEZE_CLASS";
        case OpCode::BUILD_LIST: return "BUILD_LIST";
        case OpCode::BUILD_DICT: return "BUILD_DICT";
        case OpCode::DICT_REST: return "DICT_REST";
        case OpCode::BUILD_SET: return "BUILD_SET";
        case OpCode::BUILD_MATRIX: return "BUILD_MATRIX";
        case OpCode::BUILD_NAMESPACE: return "BUILD_NAMESPACE";
        case OpCode::NAMESPACE_BEGIN: return "NAMESPACE_BEGIN";
        case OpCode::LIST_INIT: return "LIST_INIT";
        case OpCode::LIST_APPEND: return "LIST_APPEND";
        case OpCode::MATRIX_COMP_INIT: return "MATRIX_COMP_INIT";
        case OpCode::MATRIX_COMP_APPEND: return "MATRIX_COMP_APPEND";
        case OpCode::MATRIX_COMP_END: return "MATRIX_COMP_END";
        case OpCode::SET_INIT: return "SET_INIT";
        case OpCode::SET_APPEND: return "SET_APPEND";
        case OpCode::DICT_INIT: return "DICT_INIT";
        case OpCode::DICT_APPEND: return "DICT_APPEND";
        case OpCode::INDEX_GET: return "INDEX_GET";
        case OpCode::INDEX_SET: return "INDEX_SET";
        case OpCode::BUILD_SLICE: return "BUILD_SLICE";
        case OpCode::MAKE_SPREAD: return "MAKE_SPREAD";
        case OpCode::STRINGIFY: return "STRINGIFY";
        case OpCode::CONCAT_STRINGS: return "CONCAT_STRINGS";
        case OpCode::FORMAT_STRING: return "FORMAT_STRING";
        case OpCode::SET_KW_ARGC: return "SET_KW_ARGC";
        case OpCode::TRY_BEGIN: return "TRY_BEGIN";
        case OpCode::TRY_END: return "TRY_END";
        case OpCode::THROW: return "THROW";
        case OpCode::THROW_TYPED: return "THROW_TYPED";
        case OpCode::ITER_INIT: return "ITER_INIT";
        case OpCode::ITER_NEXT: return "ITER_NEXT";
        case OpCode::IN: return "IN";
        case OpCode::IS_SUBSET: return "IS_SUBSET";
        case OpCode::IMPORT: return "IMPORT";
        case OpCode::INCLUDE: return "INCLUDE";
        case OpCode::DEFER: return "DEFER";
        case OpCode::RUN_DEFERS: return "RUN_DEFERS";
        case OpCode::ASSERT_PARAM_TYPE: return "ASSERT_PARAM_TYPE";
        case OpCode::ASSERT_RETURN_TYPE: return "ASSERT_RETURN_TYPE";
        case OpCode::ASSERT_TYPE: return "ASSERT_TYPE";
        case OpCode::MATCH_TYPE: return "MATCH_TYPE";
        case OpCode::MATCH_SHAPE: return "MATCH_SHAPE";
        case OpCode::CMP: return "CMP";
        case OpCode::MATCH_INIT: return "MATCH_INIT";
        default: return "UNKNOWN";
    }
}

// ============================================================================
// 32-bit 指令编码与解码宏
// 格式 A (iABC) : [OpCode:8] [A:8] [B:8] [C:8]
// 格式 B (iABx) : [OpCode:8] [A:8] [Bx:16]
// 格式 C (iAsBx): [OpCode:8] [A:8] [sBx:16]
// 格式 D (iAx)  : [OpCode:8] [Ax:24]
// 格式 E (isAx) : [OpCode:8] [sAx:24]
// ============================================================================
using Instruction = uint32_t;

// 提取字段
inline OpCode GET_OPCODE(Instruction i) { return static_cast<OpCode>(i & 0xFF); }
inline int GET_A(Instruction i) { return (i >> 8) & 0xFF; }
inline int GET_B(Instruction i) { return (i >> 16) & 0xFF; }
inline int GET_C(Instruction i) { return (i >> 24) & 0xFF; }
inline int GET_Bx(Instruction i) { return i >> 16; }
inline int GET_sBx(Instruction i) { return static_cast<int>(i >> 16) - 0x7FFF; } // 偏移量 0x7FFF
inline int GET_Ax(Instruction i) { return i >> 8; }
inline int GET_sAx(Instruction i) { return static_cast<int>(i >> 8) - 0x7FFFFF; } // 偏移量 0x7FFFFF

// 构造指令
inline Instruction CREATE_ABC(OpCode op, int a, int b, int c) {
    return (static_cast<uint32_t>(op) & 0xFF) |
           ((static_cast<uint32_t>(a) & 0xFF) << 8) |
           ((static_cast<uint32_t>(b) & 0xFF) << 16) |
           ((static_cast<uint32_t>(c) & 0xFF) << 24);
}

inline Instruction CREATE_ABx(OpCode op, int a, int bx) {
    return (static_cast<uint32_t>(op) & 0xFF) |
           ((static_cast<uint32_t>(a) & 0xFF) << 8) |
           ((static_cast<uint32_t>(bx) & 0xFFFF) << 16);
}

inline Instruction CREATE_AsBx(OpCode op, int a, int sbx) {
    return CREATE_ABx(op, a, sbx + 0x7FFF);
}

inline Instruction CREATE_Ax(OpCode op, int ax) {
    return (static_cast<uint32_t>(op) & 0xFF) |
           ((static_cast<uint32_t>(ax) & 0xFFFFFF) << 8);
}

inline Instruction CREATE_sAx(OpCode op, int sax) {
    return CREATE_Ax(op, sax + 0x7FFFFF);
}

// ============================================================================
// K-Bit 常量复用机制与 EXTRAARG 转义标志
// B 和 C 操作数的最高位 (第 8 位，即 0x80) 为 1 时，表示常量池索引 (0~127)
// ============================================================================
constexpr int BITRK = 0x80;
inline bool ISK(int x) { return (x & BITRK) != 0; }
inline int INDEXK(int x) { return x & ~BITRK; }
inline int RKASK(int x) { return x | BITRK; }

// 转义标志定义
constexpr int ESCAPE_NORMAL_8 = 0xFF;    // 普通 8-bit 操作数 (如 A) 的转义标志
constexpr int ESCAPE_NORMAL_16 = 0xFFFF; // 普通 16-bit 操作数 (如 Bx) 的转义标志
constexpr int ESCAPE_KBIT_REG = 0x7F;    // K-Bit 寄存器的转义标志 (127)
constexpr int ESCAPE_KBIT_CONST = 0xFF;  // K-Bit 常量的转义标志 (255)

// ============================================================================
// 寄存器机 Chunk (存储字节码与元数据)
// ============================================================================
struct InlineCache {
    uint32_t nameIdx = 0;
    int cachedGlobalSlot = -1;
    uint64_t cachedClassId = 0;
    ObjClosure* cachedMethod = nullptr;
    ObjClass* cachedClass = nullptr;
    int cachedFieldIndex = -1;
    BuiltinType cachedBuiltinType = BuiltinType::UNKNOWN;
    std::any cachedNativeFn;
};

struct ShapePattern {
    uint32_t minRows;
    uint32_t maxRows;
    uint32_t minCols;
    uint32_t maxCols;
    uint8_t exactMask;
};

struct MatrixShape {
    uint16_t rows;
    std::vector<uint16_t> rowCols;
};

struct ArgSource {
    uint8_t argIndex;
    uint8_t sourceType;
    uint32_t sourceRef;
    uint32_t kwNameIdx = 0; // ★ 记录命名参数的键名常量池索引
    bool isConst = false;   // ★ const 实参（传给 ref 参数时报错）
};

struct CallSignature {
    std::vector<ArgSource> refs;
};

// Constant-pool identity is type-sensitive: int32(1) and double(1.0) must
// remain distinct constants because arithmetic and display semantics differ.
static inline uint32_t constantTypeTag(const Value& v) {
    if (v.isNone()) return 1;
    if (v.isUninit()) return 2;
    if (v.isBool()) return 3;
    if (v.isInt32()) return 4;
    if (v.isFloat()) return 5;
    return 100u + static_cast<uint32_t>(v.asObj()->type);
}

static inline uint64_t doubleBits(double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    return bits;
}

static inline bool sameDoubleBits(double a, double b) {
    return doubleBits(a) == doubleBits(b);
}

struct ConstantPoolHash {
    size_t operator()(const Value& v) const {
        return ValueHasher{}(v) ^ (static_cast<size_t>(constantTypeTag(v)) * 0x9E3779B97F4A7C15ULL);
    }
};

struct ConstantPoolEqual {
    bool operator()(const Value& a, const Value& b) const {
        if (constantTypeTag(a) != constantTypeTag(b)) return false;
        if (a.isNone() || a.isUninit()) return true;
        if (a.isBool()) return a.asBool() == b.asBool();
        if (a.isInt32()) return a.asInt32() == b.asInt32();
        if (a.isFloat()) return sameDoubleBits(a.asFloatRaw(), b.asFloatRaw());
        Obj* ao = a.asObj();
        Obj* bo = b.asObj();
        switch (ao->type) {
            case ObjType::STRING: return static_cast<ObjString*>(ao)->str == static_cast<ObjString*>(bo)->str;
            case ObjType::BIGINT: return static_cast<ObjBigInt*>(ao)->num == static_cast<ObjBigInt*>(bo)->num;
            case ObjType::FRACTION: return static_cast<ObjFraction*>(ao)->frac == static_cast<ObjFraction*>(bo)->frac;
            case ObjType::COMPLEX: {
                const auto& ac = static_cast<ObjComplex*>(ao)->comp;
                const auto& bc = static_cast<ObjComplex*>(bo)->comp;
                return sameDoubleBits(ac.real, bc.real) &&
                       sameDoubleBits(ac.imag, bc.imag);
            }
            case ObjType::REAL_MATRIX: {
                const auto& am = static_cast<ObjRealMatrix*>(ao)->mat;
                const auto& bm = static_cast<ObjRealMatrix*>(bo)->mat;
                if (am.getRows() != bm.getRows() || am.getCols() != bm.getCols()) return false;
                const auto& ar = am.rawData();
                const auto& br = bm.rawData();
                if (ar.size() != br.size()) return false;
                for (size_t i = 0; i < ar.size(); ++i) {
                    if (!sameDoubleBits(ar[i], br[i])) return false;
                }
                return true;
            }
            case ObjType::COMPLEX_MATRIX: {
                const auto& am = static_cast<ObjComplexMatrix*>(ao)->mat;
                const auto& bm = static_cast<ObjComplexMatrix*>(bo)->mat;
                if (am.getRows() != bm.getRows() || am.getCols() != bm.getCols()) return false;
                const auto& ar = am.rawData();
                const auto& br = bm.rawData();
                if (ar.size() != br.size()) return false;
                for (size_t i = 0; i < ar.size(); ++i) {
                    if (!sameDoubleBits(ar[i].real, br[i].real) ||
                        !sameDoubleBits(ar[i].imag, br[i].imag)) return false;
                }
                return true;
            }
            case ObjType::SYM_MATRIX: {
                const auto& am = static_cast<ObjSymMatrix*>(ao)->mat;
                const auto& bm = static_cast<ObjSymMatrix*>(bo)->mat;
                if (am.getRows() != bm.getRows() || am.getCols() != bm.getCols()) return false;
                return am.rawData() == bm.rawData();
            }
            case ObjType::SYMBOLIC:
                return static_cast<ObjSym*>(ao)->sym.toString() == static_cast<ObjSym*>(bo)->sym.toString();
            default:
                return ao == bo;
        }
    }
};

class Chunk {
public:
    std::vector<Instruction> code;
    std::vector<uint8_t> typeFeedback; // ★ JIT Tier 0 Profiling
    std::vector<uint32_t> osrCounters; // ★ JIT OSR Profiling (Step 78)
    std::vector<uint8_t> osrLoopHeaderFlags; // ★ 真正的循环头标志（基于 CFG 回边，Step 78+）
    bool osrLoopHeadersComputed = false; // ★ osrLoopHeaderFlags 是否已计算
    std::vector<Value> constants;
    std::unordered_map<Value, uint32_t, ConstantPoolHash, ConstantPoolEqual> constantIndex;
    std::vector<int> lines;
    std::vector<InlineCache> inlineCaches;
    std::vector<ShapePattern> shapePatterns;
    std::vector<MatrixShape> matrixShapes;
    std::vector<CallSignature> callSignatures;

    void write(Instruction inst, int line) {
        code.push_back(inst);
        typeFeedback.push_back(0); // 初始化为 0 (Uninitialized)
        osrCounters.push_back(0);  // 初始化为 0
        osrLoopHeaderFlags.push_back(0); // 循环头标志，由 CFG 分析填充
        lines.push_back(line);
    }

    uint32_t addConstant(const Value& val) {
        auto it = constantIndex.find(val);
        if (it != constantIndex.end()) return it->second;
        uint32_t index = static_cast<uint32_t>(constants.size());
        constants.push_back(val);
        constantIndex.emplace(val, index);
        return index;
    }

    uint32_t addInlineCache(uint32_t nameIdx) {
        inlineCaches.push_back(InlineCache{nameIdx, -1});
        return static_cast<uint32_t>(inlineCaches.size() - 1);
    }

    uint32_t addShapePattern(uint32_t minR, uint32_t maxR, uint32_t minC, uint32_t maxC, uint8_t mask) {
        shapePatterns.push_back({minR, maxR, minC, maxC, mask});
        return static_cast<uint32_t>(shapePatterns.size() - 1);
    }

    uint32_t addMatrixShape(uint16_t rows, const std::vector<uint16_t>& rowCols) {
        matrixShapes.push_back({rows, rowCols});
        return static_cast<uint32_t>(matrixShapes.size() - 1);
    }

    uint32_t addCallSignature(const std::vector<ArgSource>& refs) {
        callSignatures.push_back({refs});
        return static_cast<uint32_t>(callSignatures.size() - 1);
    }

    void disassemble(const std::string& name, bool verbose = false) const {
        std::cout << "=== " << name << " ===" << std::endl;
        for (int offset = 0; offset < static_cast<int>(code.size()); ) {
            offset += 1 + disassembleInstruction(offset, verbose);
        }
        std::cout << "==================" << std::endl;
    }

    int disassembleInstruction(int offset, bool verbose = false) const {
        std::ostringstream line;
        std::string pendingComment;
        int extra = 0;
        std::vector<std::pair<int, std::string>> extraWords;
        Instruction inst = code[offset];
        line << std::right << std::setw(4) << std::setfill('0') << offset << "  " << std::setfill(' ');

        if (offset > 0 && lines[offset] == lines[offset - 1])
            line << "   | ";
        else
            line << std::right << std::setw(4) << lines[offset] << " ";

        OpCode op = GET_OPCODE(inst);
        std::string opName = opCodeToString(op);
        line << std::left << std::setw(20) << opName;

        int a = GET_A(inst);
        int b = GET_B(inst);
        int c = GET_C(inst);
        int bx = GET_Bx(inst);
        int sbx = GET_sBx(inst);
        int ax = GET_Ax(inst);
        int sax = GET_sAx(inst);

        auto formatConstant = [&](int idx) -> std::string {
            if (idx < 0 || idx >= static_cast<int>(constants.size())) return "?";
            const Value& v = constants[idx];
            if (v.isString()) return "\"" + v.asString() + "\"";
            return v.toRepr();
        };

        auto readExtra = [&](const std::string& operand) -> int {
            int pos = offset + 1 + extra;
            if (pos >= static_cast<int>(code.size())) return -1;
            ++extra;
            extraWords.push_back({pos, operand});
            return GET_Ax(code[pos]);
        };

        auto formatRK = [&](int rk, const char* operand) -> std::string {
            if (rk == ESCAPE_KBIT_CONST) {
                int idx = readExtra(operand);
                if (idx < 0) return "K(?)";
                return "K(" + std::to_string(idx) + ":" + formatConstant(idx) + ")";
            }
            if (rk == ESCAPE_KBIT_REG) {
                int reg = readExtra(operand);
                if (reg < 0) return "R(?)";
                return "R(" + std::to_string(reg) + ")";
            }
            if (ISK(rk)) {
                int idx = INDEXK(rk);
                return "K(" + std::to_string(idx) + ":" + formatConstant(idx) + ")";
            }
            return "R(" + std::to_string(rk) + ")";
        };

        auto trailing = [&](const std::string& compact, const std::string& expanded) {
            const std::string& text = verbose ? expanded : compact;
            if (!text.empty()) pendingComment = text;
        };
        auto scratchSuffix = [](int r) -> std::string {
            return (r >= 124 && r <= 126) ? " (scratch)" : "";
        };
        auto cacheName = [&](int idx) -> std::string {
            if (idx < 0 || idx >= static_cast<int>(inlineCaches.size())) return "";
            int nameIdx = inlineCaches[idx].nameIdx;
            if (nameIdx < 0 || nameIdx >= static_cast<int>(constants.size())) return "";
            return constants[nameIdx].asString();
        };

        switch (op) {
            case OpCode::ADD: case OpCode::SUB: case OpCode::MUL: case OpCode::DIV: case OpCode::IDIV:
            case OpCode::MOD: case OpCode::POW: case OpCode::LDIV: case OpCode::BAND:
            case OpCode::BOR: case OpCode::BXOR: case OpCode::SHL: case OpCode::SHR:
            case OpCode::EQ: case OpCode::NEQ: case OpCode::LT: case OpCode::LE:
            case OpCode::GT: case OpCode::GE: case OpCode::CMP: case OpCode::IS: {
                std::string bText = formatRK(b, "B");
                std::string cText = formatRK(c, "C");
                line << "R(" << a << ") " << bText << " " << cText;
                const char* sym = "?";
                switch (op) {
                    case OpCode::ADD: sym = "+"; break;
                    case OpCode::SUB: sym = "-"; break;
                    case OpCode::MUL: sym = "*"; break;
                    case OpCode::DIV: sym = "/"; break;
                    case OpCode::IDIV: sym = "~/"; break;
                    case OpCode::MOD: sym = "%"; break;
                    case OpCode::POW: sym = "^"; break;
                    case OpCode::LDIV: sym = "\\"; break;
                    case OpCode::BAND: sym = "&"; break;
                    case OpCode::BOR: sym = "|"; break;
                    case OpCode::BXOR: sym = "^^"; break;
                    case OpCode::SHL: sym = "<<"; break;
                    case OpCode::SHR: sym = ">>"; break;
                    case OpCode::EQ: sym = "=="; break;
                    case OpCode::NEQ: sym = "!="; break;
                    case OpCode::LT: sym = "<"; break;
                    case OpCode::LE: sym = "<="; break;
                    case OpCode::GT: sym = ">"; break;
                    case OpCode::GE: sym = ">="; break;
                    case OpCode::CMP: sym = "<=>"; break;
                    case OpCode::IS: sym = "is"; break;
                    default: break;
                }
                trailing("", "R(" + std::to_string(a) + ") := " + bText + " " + sym + " " + cText);
                break;
            }
            
            case OpCode::BUILD_LIST: case OpCode::BUILD_DICT: case OpCode::BUILD_SET:
            case OpCode::CONCAT_STRINGS: case OpCode::DICT_REST: case OpCode::BUILD_MATRIX:
            case OpCode::INDEX_GET: case OpCode::INDEX_SET: 
            case OpCode::BUILD_SLICE:
            case OpCode::MAKE_SPREAD:
            case OpCode::ITER_INIT: case OpCode::IN: case OpCode::MATCH_SHAPE:
            case OpCode::DICT_APPEND:
                line << "R(" << a << ") " << b << " " << c;
                break;

            case OpCode::FORMAT_STRING: {
                line << "R(" << a << ") " << b << " " << c;
                std::string spec = (c != ESCAPE_NORMAL_8 && c < static_cast<int>(constants.size()))
                    ? formatConstant(c) : "?";
                trailing(spec, "R(" + std::to_string(a) + ") := format(R(" + std::to_string(b) + "), " + spec + ")");
                break;
            }

            case OpCode::NAMESPACE_BEGIN: {
                trailing("begin namespace", "push namespace include context");
                break;
            }
            case OpCode::BUILD_NAMESPACE: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = (b != ESCAPE_NORMAL_8 && b < static_cast<int>(constants.size()))
                    ? constants[b].asString() : "";
                trailing(name, "R(" + std::to_string(a) + ") := namespace(" + name + ", "
                         + std::to_string(c) + " entries)");
                break;
            }

            case OpCode::ASSERT_PARAM_TYPE: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = (c != ESCAPE_NORMAL_8 && c < static_cast<int>(constants.size()))
                    ? constants[c].asString() : "";
                trailing(name, "assert_param(R(" + std::to_string(a) + "), param "
                         + std::to_string(b) + ", " + name + ")");
                break;
            }

            case OpCode::ASSERT_TYPE: {
                line << "R(" << a << ") R(" << b << ") " << c;
                std::string name = (c != ESCAPE_NORMAL_8 && c < static_cast<int>(constants.size()))
                    ? constants[c].asString() : "";
                trailing(name, "assert_type(R(" + std::to_string(a) + "), R("
                         + std::to_string(b) + "), " + name + ")");
                break;
            }

            case OpCode::GET_PROP: case OpCode::GET_PRIVATE: case OpCode::TRY_GET_PROP: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = cacheName(c);
                std::string semantic;
                std::string rs = "R(" + std::to_string(a) + ")";
                std::string obj = "R(" + std::to_string(b) + ")";
                if (op == OpCode::GET_PROP) semantic = rs + " := " + obj + "." + name;
                else if (op == OpCode::GET_PRIVATE) semantic = rs + " := " + obj + ".private." + name;
                else semantic = rs + ", R(" + std::to_string(a + 1) + ") := try_get(" + obj + ", " + name + ")";
                trailing(name, semantic);
                break;
            }

            case OpCode::SET_PROP: case OpCode::SET_PRIVATE: case OpCode::DEFINE_PRIVATE:
            case OpCode::DEFINE_PRIVATE_CONST: case OpCode::DEFINE_PROP: case OpCode::DEFINE_PROP_CONST: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = cacheName(b);
                std::string obj = "R(" + std::to_string(a) + ")";
                std::string val = "R(" + std::to_string(c) + ")";
                std::string semantic;
                if (op == OpCode::SET_PROP) semantic = obj + "." + name + " := " + val;
                else if (op == OpCode::SET_PRIVATE) semantic = obj + ".private." + name + " := " + val;
                else if (op == OpCode::DEFINE_PRIVATE) semantic = "define private " + name + " on " + obj + " := " + val;
                else if (op == OpCode::DEFINE_PRIVATE_CONST) semantic = "define const private " + name + " on " + obj + " := " + val;
                else if (op == OpCode::DEFINE_PROP) semantic = "define " + name + " on " + obj + " := " + val;
                else semantic = "define const " + name + " on " + obj + " := " + val;
                trailing(name, semantic);
                break;
            }

            case OpCode::INVOKE: case OpCode::TAIL_INVOKE:
            case OpCode::INVOKE_PRIVATE: case OpCode::TAIL_INVOKE_PRIVATE:
            case OpCode::INVOKE_FALLBACK: case OpCode::TAIL_INVOKE_FALLBACK: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = cacheName(c);
                std::string rs = "R(" + std::to_string(a) + ")";
                std::string prefix = (op == OpCode::TAIL_INVOKE || op == OpCode::TAIL_INVOKE_PRIVATE
                                      || op == OpCode::TAIL_INVOKE_FALLBACK) ? "tail " : "";
                std::string args = (b > 0)
                    ? "(args R(" + std::to_string(a + 1) + ")..R(" + std::to_string(a + b) + "))"
                    : "()";
                std::string semantic = prefix + rs + " := " + rs + "." + name + args;
                trailing(name, semantic);
                break;
            }

            case OpCode::MATCH_TYPE: case OpCode::IS_SUBSET:
                line << "R(" << a << ") " << b << " " << c;
                break;

            case OpCode::MATCH_INIT:
                line << "R(" << a << ") " << b;
                trailing("match_view(R(" + std::to_string(b) + "))",
                         "R(" + std::to_string(a) + ") := match_view(R(" + std::to_string(b) + "))");
                break;

            case OpCode::SUPER_INVOKE: case OpCode::TAIL_SUPER_INVOKE: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = (c != ESCAPE_NORMAL_8 && c < static_cast<int>(constants.size()))
                    ? constants[c].asString() : "";
                std::string rs = "R(" + std::to_string(a) + ")";
                std::string args = (b > 0)
                    ? "(args R(" + std::to_string(a + 1) + ")..R(" + std::to_string(a + b) + "))"
                    : "()";
                trailing(name, rs + " := super(" + rs + ")." + name + args);
                break;
            }

            case OpCode::METHOD: case OpCode::METHOD_PRIVATE: case OpCode::METHOD_CONST:
            case OpCode::METHOD_PRIVATE_CONST: case OpCode::METHOD_ABSTRACT:
            case OpCode::METHOD_ABSTRACT_PRIVATE: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = (b != ESCAPE_NORMAL_8 && b < static_cast<int>(constants.size()))
                    ? constants[b].asString() : "";
                std::string obj = "R(" + std::to_string(a) + ")";
                std::string val = "R(" + std::to_string(c) + ")";
                std::string prefix;
                if (op == OpCode::METHOD_PRIVATE) prefix = "private ";
                else if (op == OpCode::METHOD_CONST) prefix = "const ";
                else if (op == OpCode::METHOD_PRIVATE_CONST) prefix = "private const ";
                else if (op == OpCode::METHOD_ABSTRACT) prefix = "abstract ";
                else if (op == OpCode::METHOD_ABSTRACT_PRIVATE) prefix = "abstract private ";
                trailing(name, "define " + prefix + "method " + name + " on " + obj + " := " + val);
                break;
            }

            case OpCode::MOVE:
                line << "R(" << a << ") " << b;
                trailing("R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := R(" + std::to_string(b) + ")");
                break;

            case OpCode::LOAD_NONE:
                line << "R(" << a << ") " << b;
                trailing("none", "R(" + std::to_string(a) + ") := none");
                break;

            case OpCode::GET_UPVAL:
                line << "R(" << a << ") " << b;
                trailing("up[" + std::to_string(b) + "]",
                         "R(" + std::to_string(a) + ") := up[" + std::to_string(b) + "]");
                break;

            case OpCode::SET_UPVAL: {
                line << "R(" << a << ") " << b;
                std::string compact = "up[" + std::to_string(b) + "]" + scratchSuffix(a);
                trailing(compact, "up[" + std::to_string(b) + "] := R(" + std::to_string(a) + ")" + scratchSuffix(a));
                break;
            }

            case OpCode::IS_UNINIT:
                line << "R(" << a << ") " << b;
                trailing("is_uninit(R(" + std::to_string(b) + "))",
                         "R(" + std::to_string(a) + ") := is_uninit(R(" + std::to_string(b) + "))");
                break;

            case OpCode::CHECK_INIT:
                if (a == ESCAPE_NORMAL_8) a = readExtra("A");
                if (b == ESCAPE_NORMAL_8) b = readExtra("B");
                if (c == ESCAPE_NORMAL_8) c = readExtra("C");
                line << "R(" << a << ") " << b;
                {
                    std::string name;
                    if (c > 0 && static_cast<size_t>(c - 1) < constants.size() &&
                        constants[c - 1].isString()) {
                        name = constants[c - 1].asString();
                    }
                    trailing("check_init(" + (name.empty() ? "R(" + std::to_string(b) + ")" : name) + ")",
                             "R(" + std::to_string(a) + ") := checked(R(" + std::to_string(b) + "))");
                }
                break;

            case OpCode::UNM:
                line << "R(" << a << ") " << b;
                trailing("R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := -R(" + std::to_string(b) + ")");
                break;

            case OpCode::NOT:
                line << "R(" << a << ") " << b;
                trailing("R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := !R(" + std::to_string(b) + ")");
                break;

            case OpCode::BNOT:
                line << "R(" << a << ") " << b;
                trailing("R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := ~R(" + std::to_string(b) + ")");
                break;

            case OpCode::TO_BOOL:
                line << "R(" << a << ") " << b;
                trailing("R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := bool(R(" + std::to_string(b) + "))");
                break;

            case OpCode::STRINGIFY:
                line << "R(" << a << ") " << b;
                trailing("R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := str(R(" + std::to_string(b) + "))");
                break;

            case OpCode::INHERIT: case OpCode::WITH_TRAIT: case OpCode::FREEZE_CLASS: case OpCode::LIST_APPEND: case OpCode::MATRIX_COMP_APPEND: case OpCode::SET_APPEND:
            case OpCode::ITER_NEXT: case OpCode::IMPORT: case OpCode::INCLUDE:
                line << "R(" << a << ") " << b;
                if (op == OpCode::INCLUDE)
                    trailing("include R(" + std::to_string(b) + ")",
                             "include R(" + std::to_string(b) + ") into current namespace");
                break;

            case OpCode::CALL: case OpCode::TAIL_CALL:
                line << "R(" << a << ") " << b << " " << c;
                break;

            case OpCode::LOAD_BOOL: {
                line << "R(" << a << ") " << b;
                std::string value = b ? "true" : "false";
                trailing(value, "R(" + std::to_string(a) + ") := " + value);
                break;
            }

            case OpCode::ASSERT_RETURN_TYPE:
                line << "R(" << a << ")";
                break;

            case OpCode::GET_SUPER: {
                line << "R(" << a << ") " << b << " " << c;
                std::string name = (c != ESCAPE_NORMAL_8 && c < static_cast<int>(constants.size()))
                    ? constants[c].asString() : "";
                trailing(name, "R(" + std::to_string(a) + ") := super(R(" + std::to_string(b) + "))." + name);
                break;
            }

            case OpCode::YIELD: {
                line << "R(" << a << ") R(" << b << ")";
                trailing("R(" + std::to_string(a) + ") := yield R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := yield R(" +
                         std::to_string(b) + "); suspend");
                break;
            }

            case OpCode::SPAWN: {
                line << "R(" << a << ") R(" << b << ")";
                if (c > 0 && c < static_cast<int>(constants.size())) {
                    line << " " << formatConstant(c);
                }
                trailing("R(" + std::to_string(a) + ") := spawn R(" + std::to_string(b) + ")",
                         "R(" + std::to_string(a) + ") := spawn R(" +
                         std::to_string(b) + ")");
                break;
            }

            case OpCode::RETURN: case OpCode::GET_SELF: case OpCode::GET_CURRENT_CLOSURE:
            case OpCode::LIST_INIT: case OpCode::MATRIX_COMP_INIT: case OpCode::MATRIX_COMP_END: case OpCode::SET_INIT: case OpCode::DICT_INIT:
            case OpCode::TRY_END: case OpCode::THROW: case OpCode::DEFER:
                line << "R(" << a << ")";
                break;

            case OpCode::RUN_DEFERS:
                line << a;
                break;

            case OpCode::LOADK: {
                line << "R(" << a << ") " << bx;
                std::string value = (bx != ESCAPE_NORMAL_16 && bx < static_cast<int>(constants.size()))
                    ? formatConstant(bx) : "?";
                trailing(value + scratchSuffix(a),
                         "R(" + std::to_string(a) + ") := " + value + scratchSuffix(a));
                break;
            }

            case OpCode::THROW_TYPED: {
                line << "R(" << a << ") " << bx;
                std::string cls = (bx != ESCAPE_NORMAL_16 && bx < static_cast<int>(constants.size()))
                    ? formatConstant(bx) : "?";
                trailing(cls, "throw " + cls + "(R(" + std::to_string(a) + "))");
                break;
            }

            case OpCode::GET_GLOBAL: case OpCode::SET_GLOBAL:
            case OpCode::SET_GLOBAL_REF: case OpCode::DEFINE_CONST_GLOBAL: {
                line << "R(" << a << ") " << bx;
                std::string name;
                if (bx != ESCAPE_NORMAL_16 && bx < static_cast<int>(inlineCaches.size())) {
                    int nameIdx = inlineCaches[bx].nameIdx;
                    if (nameIdx < static_cast<int>(constants.size())) {
                        name = constants[nameIdx].asString();
                    }
                }
                if (!name.empty()) {
                    std::string rs = "R(" + std::to_string(a) + ")";
                    std::string semantic;
                    if (op == OpCode::GET_GLOBAL) semantic = rs + " := global(" + name + ")";
                    else if (op == OpCode::SET_GLOBAL) semantic = "global(" + name + ") := " + rs;
                    else if (op == OpCode::SET_GLOBAL_REF) semantic = "globalRef(" + name + ") := " + rs;
                    else semantic = "const global(" + name + ") := " + rs;
                    trailing(name, semantic);
                }
                break;
            }

            case OpCode::CLASS: case OpCode::TRAIT: {
                line << "R(" << a << ") " << bx;
                std::string name = (bx != ESCAPE_NORMAL_16 && bx < static_cast<int>(constants.size()))
                    ? constants[bx].asString() : "";
                trailing(name, "R(" + std::to_string(a) + ") := "
                         + (op == OpCode::CLASS ? "class(" : "trait(") + name + ")");
                break;
            }

            case OpCode::CLOSURE: {
                line << "R(" << a << ") " << bx;
                int fnIdx = -1;
                if (bx != ESCAPE_NORMAL_16 && bx < static_cast<int>(constants.size()))
                    fnIdx = static_cast<int>(std::round(constants[bx].asFloat()));
                std::string fn = "fn[" + std::to_string(fnIdx) + "]";
                trailing(fn, "R(" + std::to_string(a) + ") := closure(" + fn + ")");
                break;
            }

            case OpCode::GET_REF_PARAM: case OpCode::SET_REF_PARAM:
                line << "R(" << a << ") " << bx;
                break;

            case OpCode::DELETE_GLOBAL: {
                line << bx;
                std::string name = (bx != ESCAPE_NORMAL_16 && bx < static_cast<int>(constants.size()))
                    ? constants[bx].asString() : "";
                trailing(name, "delete global(" + name + ")");
                break;
            }

            case OpCode::PASS_REFS:
                line << bx;
                break;

            case OpCode::JMP_TRUE: case OpCode::JMP_FALSE: case OpCode::TRY_BEGIN: {
                bool silentTry = false;
                if (op == OpCode::TRY_BEGIN) {
                    silentTry = (a & 0x80) != 0;
                    a &= 0x7F;
                }
                line << "R(" << a << ") " << sbx;
                int target = offset + 1 + sbx;
                std::string t = std::to_string(target);
                if (op == OpCode::JMP_TRUE)
                    trailing("-> " + t, "if R(" + std::to_string(a) + ") goto " + t);
                else if (op == OpCode::JMP_FALSE)
                    trailing("-> " + t, "unless R(" + std::to_string(a) + ") goto " + t);
                else
                    trailing(silentTry ? ("silent try -> " + t) : ("try -> " + t),
                             (silentTry ? "silent try R(" : "try R(") + std::to_string(a)
                             + ") -> " + t);
                break;
            }

            case OpCode::EXTRAARG:
            case OpCode::SET_KW_ARGC:
                line << ax;
                break;

            case OpCode::JMP: {
                line << sax;
                int target = offset + 1 + sax;
                std::string t = std::to_string(target);
                trailing("-> " + t, "goto " + t);
                break;
            }

            default:
                line << "?";
                break;
        }
        if (verbose) {
            std::string semantic;
            switch (op) {
                case OpCode::CONCAT_STRINGS:
                    semantic = (c > 0)
                        ? "R(" + std::to_string(a) + ") := concat(R(" + std::to_string(b) + ")..R("
                          + std::to_string(b + c - 1) + "))"
                        : "R(" + std::to_string(a) + ") := concat()";
                    break;
                case OpCode::BUILD_LIST:
                    semantic = "R(" + std::to_string(a) + ") := list(" + std::to_string(c) + " items from R("
                             + std::to_string(b) + "))";
                    break;
                case OpCode::BUILD_DICT:
                    semantic = "R(" + std::to_string(a) + ") := dict(" + std::to_string(c) + " pairs from R("
                             + std::to_string(b) + "))";
                    break;
                case OpCode::BUILD_SET:
                    semantic = "R(" + std::to_string(a) + ") := set(" + std::to_string(c) + " items from R("
                             + std::to_string(b) + "))";
                    break;
                case OpCode::IN:
                    semantic = "R(" + std::to_string(a) + ") := R(" + std::to_string(b) + ") in R("
                             + std::to_string(c) + ")";
                    break;
                case OpCode::INDEX_GET:
                    semantic = "R(" + std::to_string(a) + ") := index(R(" + std::to_string(b) + "), "
                             + std::to_string(c) + " dims)";
                    break;
                case OpCode::INDEX_SET:
                    semantic = "R(" + std::to_string(a) + ")["
                             + std::to_string(c) + " dims] := R(" + std::to_string(a + c + 1) + ")";
                    break;
                case OpCode::RETURN:
                    semantic = "return R(" + std::to_string(a) + ")";
                    break;
                case OpCode::CALL:
                case OpCode::TAIL_CALL:
                    semantic = std::string(op == OpCode::TAIL_CALL ? "tail " : "")
                             + "call R(" + std::to_string(b) + "), " + std::to_string(c) + " args -> R("
                             + std::to_string(a) + ")";
                    break;
                case OpCode::GET_REF_PARAM:
                    semantic = "R(" + std::to_string(a) + ") := refParam[" + std::to_string(bx) + "]";
                    break;
                case OpCode::SET_REF_PARAM:
                    semantic = "refParam[" + std::to_string(bx) + "] := R(" + std::to_string(a) + ")";
                    break;
                case OpCode::PASS_REFS:
                    semantic = "pass_refs(sig[" + std::to_string(bx) + "])";
                    break;
                case OpCode::MATCH_TYPE:
                    semantic = "R(" + std::to_string(a) + ") := match_type(R(" + std::to_string(b)
                             + "), R(" + std::to_string(c) + "))";
                    break;
                case OpCode::IS_SUBSET:
                    semantic = "R(" + std::to_string(a) + ") := R(" + std::to_string(b) + ") <: R("
                             + std::to_string(c) + ")";
                    break;
                case OpCode::INHERIT:
                    semantic = "R(" + std::to_string(a) + ") inherits R(" + std::to_string(b) + ")";
                    break;
                case OpCode::WITH_TRAIT:
                    semantic = "R(" + std::to_string(a) + ") with R(" + std::to_string(b) + ")";
                    break;
                case OpCode::FREEZE_CLASS:
                    semantic = "freeze R(" + std::to_string(a) + ")";
                    break;
                case OpCode::LIST_APPEND:
                    semantic = "R(" + std::to_string(a) + ").append(R(" + std::to_string(b) + "))";
                    break;
                case OpCode::MATRIX_COMP_APPEND:
                    semantic = "R(" + std::to_string(a) + ").append(toMatrix(R(" + std::to_string(b) + ")))";
                    break;
                case OpCode::SET_APPEND:
                    semantic = "R(" + std::to_string(a) + ").add(R(" + std::to_string(b) + "))";
                    break;
                case OpCode::ITER_NEXT:
                    semantic = "R(" + std::to_string(a) + ") := next(R(" + std::to_string(b) + "))";
                    break;
                case OpCode::IMPORT:
                    semantic = "R(" + std::to_string(a) + ") := import(R(" + std::to_string(b) + "))";
                    break;
                case OpCode::ASSERT_RETURN_TYPE:
                    semantic = "assert_return(R(" + std::to_string(a) + "))";
                    break;
                case OpCode::GET_SELF:
                    semantic = "R(" + std::to_string(a) + ") := self";
                    break;
                case OpCode::GET_CURRENT_CLOSURE:
                    semantic = "R(" + std::to_string(a) + ") := current_closure";
                    break;
                case OpCode::LIST_INIT:
                    semantic = "R(" + std::to_string(a) + ") := []";
                    break;
                case OpCode::MATRIX_COMP_INIT:
                    semantic = "R(" + std::to_string(a) + ") := []";
                    break;
                case OpCode::MATRIX_COMP_END:
                    semantic = "R(" + std::to_string(a) + ") := hcat(R(" + std::to_string(a) + "))";
                    break;
                case OpCode::SET_INIT:
                    semantic = "R(" + std::to_string(a) + ") := @{}";
                    break;
                case OpCode::DICT_INIT:
                    semantic = "R(" + std::to_string(a) + ") := {}";
                    break;
                case OpCode::TRY_END:
                    semantic = "pop try handler";
                    break;
                case OpCode::THROW:
                    semantic = "throw R(" + std::to_string(a) + ")";
                    break;
                case OpCode::DEFER:
                    semantic = "defer R(" + std::to_string(a) + ")";
                    break;
                case OpCode::RUN_DEFERS:
                    semantic = "run_defers(" + std::to_string(a) + ")";
                    break;
                case OpCode::EXTRAARG:
                    semantic = "extended operand = " + std::to_string(ax);
                    break;
                case OpCode::SET_KW_ARGC:
                    semantic = "kwArgc := " + std::to_string(ax);
                    break;
                case OpCode::DICT_REST:
                    semantic = "R(" + std::to_string(a) + ") := dict_rest(R(" + std::to_string(b)
                             + "), exclude = R(" + std::to_string(c) + "))";
                    break;
                case OpCode::BUILD_MATRIX:
                    semantic = "R(" + std::to_string(a) + ") := matrix(R(" + std::to_string(b)
                             + ")..., shape[" + std::to_string(c) + "])";
                    break;
                case OpCode::BUILD_SLICE:
                    semantic = "R(" + std::to_string(a) + ") := slice(R(" + std::to_string(b)
                             + "), R(" + std::to_string(b + 1) + "), R(" + std::to_string(b + 2) + "))";
                    break;
                case OpCode::MAKE_SPREAD:
                    semantic = "R(" + std::to_string(a) + ") := spread(R(" + std::to_string(b)
                             + "), keyword = " + std::to_string(c) + ")";
                    break;
                case OpCode::ITER_INIT:
                    semantic = "R(" + std::to_string(a) + ") := iter(R(" + std::to_string(b)
                             + "), destruct = " + std::to_string(c) + ")";
                    break;
                case OpCode::DICT_APPEND:
                    semantic = "R(" + std::to_string(a) + ")[R(" + std::to_string(b) + ")] := R("
                             + std::to_string(c) + ")";
                    break;
                case OpCode::MATCH_SHAPE:
                    semantic = "R(" + std::to_string(a) + ") := match_shape(R(" + std::to_string(b)
                             + "), shape[" + std::to_string(c) + "])";
                    break;
                default:
                    break;
            }
            if (!semantic.empty() && pendingComment.empty()) pendingComment = semantic;
        }
        std::string rendered = line.str();
        std::cout << rendered;
        if (!pendingComment.empty()) {
            constexpr std::size_t commentColumn = 56;
            if (rendered.size() < commentColumn)
                std::cout << std::string(commentColumn - rendered.size(), ' ');
            else
                std::cout << "  ";
            std::cout << "; " << pendingComment;
        }
        std::cout << std::endl;
        if (verbose) {
            for (const auto& [pos, operand] : extraWords) {
                std::cout << std::right << std::setw(4) << std::setfill('0') << pos << "  "
                          << std::setfill(' ') << std::right << std::setw(4)
                          << (pos < static_cast<int>(lines.size()) ? lines[pos] : 0) << " "
                          << std::left << std::setw(20) << "EXTRAARG"
                          << GET_Ax(code[pos]) << "  ; " << operand
                          << " operand of " << opName << "@" << offset << std::endl;
            }
        }
        return extra;
    }
};

struct CompiledFunction {
    std::string name;
    std::string sourceFile;
    int arity = 0;
    int maxArity = 0;
    int localCount = 0;
    std::string restName;                 // ★ rest 参数名（空 = 无）
    std::vector<std::string> kwargNames;  // ★ 仅关键字参数名
    std::string kwargsName;               // ★ kwargs 参数名（空 = 无）
    uint32_t callCount = 0; // ★ JIT Warm-up Profiling Counter
    Chunk chunk;

    std::vector<int> paramTypeRegs;
    int returnTypeReg = -1;

    struct UpvalueInfo {
        std::string name;
        bool isLocal = false;
        int index = 0;
        bool isRef = false;
        bool isGlobal = false;
        bool isExplicitState = false;
        bool isRefParam = false;
        bool isCapturedState = false;
    };
    std::vector<UpvalueInfo> upvalues;
    std::vector<bool> paramIsRef;
    std::vector<bool> paramIsConst;
    std::vector<bool> kwargIsRef;
    std::vector<bool> kwargIsConst;
    std::vector<bool> kwargHasDefault;
    std::vector<std::string> paramNames;
    int refCount = 0;
};

} // namespace jc

#endif // JC2_BYTECODE_H
