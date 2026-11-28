// Value.h
#ifndef JC2_VALUE_H
#define JC2_VALUE_H

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4702) 
#endif

#include <any>
#include <variant>
#include <string>
#include <stdexcept>
#include <iostream>
#include <cmath>
#include <vector>
#include <memory>
#include <sstream>
#include <iomanip>
#include <bit>
#include <numeric> 
#include <map>
#include <unordered_map>
#include <functional>
#include <set>
#include <filesystem>
#include "../math/Complex.h"
#include "../math/Matrix.h"
#include "../math/BigInt.h"
#include "../frontend/Expr.h"
#include "../math/Fraction.h"
#include "../math/Base.h"
#include "../math/Tolerance.h"
#include "GcHeap.h"
#include "Exceptions.h"
#include "../cas/Symbolic.h" 
#include "../cas/SymMatrix.h"
#include "SipHash.h"

namespace jc {
    // VM 内核态隔离墙：内部名统一用 <...> 包裹，用户态（含宏注入）不得引用。
    inline bool isReservedInternalName(const std::string& name) {
        return name.size() >= 2 && name.front() == '<' && name.back() == '>';
    }
    class Value;
    std::string setValueKey(const Value& v);

    struct ValueHasher {
        size_t operator()(const Value& v) const;
    };
    struct ValueEqual {
        bool operator()(const Value& lhs, const Value& rhs) const;
    };

    struct RecursionGuard {
        std::vector<const void*>& vis;
        bool isCycle;
        RecursionGuard(std::vector<const void*>& v, const void* p) : vis(v) {
            isCycle = (std::find(vis.begin(), vis.end(), p) != vis.end());
            if (!isCycle) vis.push_back(p);
        }
        ~RecursionGuard() {
            if (!isCycle) vis.pop_back(); // 退出时自动抹除足迹
        }
    };

    // =======================================================
    // NaN-Boxing 核心宏定义
    // =======================================================
    #define QNAN     ((uint64_t)0x7ffc000000000000)
    #define SIGN_BIT ((uint64_t)0x8000000000000000)
    #define TAG_NONE 1
    #define TAG_FALSE 2
    #define TAG_TRUE 3
    #define TAG_UNINIT 4
    #define INT32_MASK (QNAN | 0x0000000100000000ULL)

    // =======================================================
    // Obj 派生类前向声明
    // =======================================================
    struct ObjString;
    struct ObjBigInt;
    struct ObjFraction;
    struct ObjComplex;
    struct ObjRealMatrix;
    struct ObjComplexMatrix;
    struct ObjSymMatrix;
    struct ObjList;
    struct ObjDict;
    struct ObjSet;
    struct ObjClosure;
    struct ObjClass;
    struct ObjInstance;
    struct ObjSuper;
    struct ObjSym;
    struct ObjNamespace;
    struct ObjUpVal;
    struct NamespaceField;
    struct ObjTypeDef;
    struct ObjSlice;
    struct ObjTask;

    inline std::unordered_map<std::string, ObjString*> g_internedStrings;
    ObjString* internString(const std::string& str);

    // Reentrancy-safe key index for ObjDict.  Hash values are cached so rehash
    // never calls user __hash__; lookups restart when a callback changes the
    // table version.
    class DictKeyIndex {
    public:
        enum class BucketState : uint8_t { Empty = 0, Used = 1, Tomb = 2 };
        struct Bucket {
            uint64_t hash = 0;
            int32_t element = -1;
            BucketState state = BucketState::Empty;
        };
        struct Iterator {
            size_t second = 0;
            bool atEnd = true;
            size_t slot = 0;
            Iterator* operator->() { return this; }
            const Iterator* operator->() const { return this; }
            bool operator==(const Iterator& other) const {
                return atEnd == other.atEnd && (atEnd || second == other.second);
            }
            bool operator!=(const Iterator& other) const { return !(*this == other); }
        };
        struct Ref {
            DictKeyIndex* index = nullptr;
            const Value* key = nullptr;
            Ref& operator=(size_t element);
        };

        explicit DictKeyIndex(ObjDict* owner) : owner_(owner) {}
        Iterator find(const Value& key) const;
        Iterator findHashed(uint64_t hash) const;
        Iterator nextHashed(Iterator it, uint64_t hash) const;
        void insertHashed(const Value& key, size_t element, uint64_t hash);
        Iterator end() const { return Iterator{}; }
        Ref operator[](const Value& key) { return Ref{this, &key}; }
        void erase(const Iterator& it);
        void clear();
        void reserve(size_t count);
        size_t size() const { return live_; }
        void compactIfNeeded();

    private:
        ObjDict* owner_;
        std::vector<Bucket> buckets_;
        std::vector<uint64_t> hashes_;
        uint64_t version_ = 0;
        uint32_t live_ = 0;
        uint32_t tombstones_ = 0;

        void setIndex(const Value& key, size_t element);
        void rehash(size_t capacity, bool compact);
        void insertHash(uint64_t hash, size_t element);
        size_t slotFor(uint64_t hash) const;
        void ensureCapacity(size_t extra);
    };

    struct ObjTypeDef;
    inline std::unordered_map<std::string, ObjTypeDef*> g_internedTypes;
    ObjTypeDef* internType(std::vector<std::variant<BuiltinType, ObjClass*>> types);

    // =======================================================
    // Obj 派生类定义
    // =======================================================
    struct ObjString : public Obj {
        std::string str;
        size_t hash;
        size_t charLength;
        bool isAscii;
        ObjString(std::string s) : str(std::move(s)) { 
            hash = sipHash24String(str);
            type = ObjType::STRING; 
            charLength = 0;
            isAscii = true;
            for (size_t i = 0; i < str.length(); ++i) {
                unsigned char c = static_cast<unsigned char>(str[i]);
                if (c >= 0x80) isAscii = false;
                if ((c & 0xC0) != 0x80) charLength++;
            }
        }
        ~ObjString() override {
            g_internedStrings.erase(str);
        }
    };
    struct ObjBigInt : public Obj {
        BigInt num;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjBigInt(BigInt n) : num(std::move(n)) { type = ObjType::BIGINT; }
    };
    struct ObjFraction : public Obj {
        Fraction frac;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjFraction(Fraction f) : frac(std::move(f)) { type = ObjType::FRACTION; }
    };
    struct ObjComplex : public Obj {
        Complex comp;
        ObjComplex(Complex c) : comp(std::move(c)) { type = ObjType::COMPLEX; }
    };
    struct ObjRealMatrix : public Obj {
        RealMatrix mat;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjRealMatrix(RealMatrix m) : mat(std::move(m)) { type = ObjType::REAL_MATRIX; }
    };
    struct ObjComplexMatrix : public Obj {
        ComplexMatrix mat;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjComplexMatrix(ComplexMatrix m) : mat(std::move(m)) { type = ObjType::COMPLEX_MATRIX; }
    };
    struct ObjSymMatrix : public Obj {
        SymMatrix mat;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjSymMatrix(SymMatrix m) : mat(std::move(m)) { type = ObjType::SYM_MATRIX; }
    };

    template<typename> struct always_false : std::false_type {};

    std::pair<bool, Value> invokeDunder(ObjInstance* inst, const char* methodName, const std::vector<Value>& args = {});

    struct SliceInfo {
        int start;
        int step;
        int count;
    };

    struct IndexRange {
        bool isSlice;
        int scalarIdx;
        SliceInfo sliceInfo;
    };

    class Value {
    public:
        uint64_t as_bits;

        inline double asFloatRaw() const {
            double d;
            std::memcpy(&d, &as_bits, sizeof(double));
            return d;
        }
        inline static Value fromFloat(double d) {
            Value v;
            if (std::isnan(d)) {
                // ★ 归一化真正的 NaN (Quiet NaN)，严格保留其作为浮点数 NaN 的语义，绝不与 none 混淆
                v.as_bits = 0x7FF8000000000000ULL;
            } else {
                std::memcpy(&v.as_bits, &d, sizeof(double));
            }
            return v;
        }
        inline static Value fromInt32(int32_t v) {
            Value val;
            val.as_bits = INT32_MASK | static_cast<uint32_t>(v);
            return val;
        }
        inline static Value fromObj(Obj* obj) {
            Value v;
            v.as_bits = obj ? (SIGN_BIT | QNAN | reinterpret_cast<uint64_t>(obj)) : (QNAN | TAG_NONE);
            if (obj) obj->refCount++;
            return v;
        }
        inline static Value fromRawBits(uint64_t bits) {
            Value v;
            v.as_bits = bits;
            if (v.isObj()) v.asObj()->refCount++;
            return v;
        }

        bool isFloat() const { return (as_bits & QNAN) != QNAN; }
        bool isInt32() const { return (as_bits & 0xFFFFFFFF00000000ULL) == INT32_MASK; }
        bool isNumber() const { return isFloat() || isInt32() || isBool(); }
        bool isObj() const { return (as_bits & (QNAN | SIGN_BIT)) == (QNAN | SIGN_BIT); }
        bool isNone() const { return as_bits == (QNAN | TAG_NONE); }
        bool isUninit() const { return as_bits == (QNAN | TAG_UNINIT); }
        bool isBool() const { return as_bits == (QNAN | TAG_FALSE) || as_bits == (QNAN | TAG_TRUE); }
        bool asBool() const { return as_bits == (QNAN | TAG_TRUE); }
        
        int32_t asInt32() const { return static_cast<int32_t>(as_bits & 0xFFFFFFFFULL); }
        double asNumber() const { 
            if (isInt32()) return static_cast<double>(asInt32());
            if (isBool()) return asBool() ? 1.0 : 0.0;
            return asFloatRaw(); 
        }

        Obj* asObj() const { return reinterpret_cast<Obj*>(as_bits & ~(SIGN_BIT | QNAN)); }
        bool isObjType(ObjType type) const { return isObj() && asObj()->type == type; }

    private:
        static std::pair<bool, BigInt> getExactIntRoot(const BigInt& base, int64_t n) {
            if (n <= 0) return { false, BigInt(0) };
            if (n == 1) return { true, base };
            bool isNeg = base.isNegative();
            if (isNeg && n % 2 == 0) return { false, BigInt(0) };
            BigInt absBase = base.abs();
            if (absBase.isZero()) return { true, BigInt(0) };
            if (absBase == BigInt(1)) return { true, isNeg ? (BigInt(0) - BigInt(1)) : BigInt(1) };
            // 用位数估算上界，极大缩小搜索空间
            std::string s = absBase.toString();
            size_t rootLen = s.length() / static_cast<size_t>(n) + 1;
            std::string upperStr = "1";
            upperStr.append(rootLen, '0');
            BigInt lower(1), upper(upperStr);
            while (!(upper < lower)) {
                BigInt mid = (lower + upper) / BigInt(2);
                BigInt midPow = mid.pow(BigInt(n));
                if (midPow == absBase) {
                    return { true, isNeg ? (BigInt(0) - mid) : mid };
                }
                else if (midPow < absBase) {
                    lower = mid + BigInt(1);
                }
                else {
                    upper = mid - BigInt(1);
                }
            }
            return { false, BigInt(0) };
        }
        // ========================================================
        // 有理数精确有理数次幂
        // (num/den) ^ (p/q) → 分子分母分别开 q 次根，再求 p 次幂
        // 返回 {是否成功, Value 结果}
        // ========================================================
        static std::pair<bool, Value> tryExactRationalPow(
            const BigInt& num, const BigInt& den, int64_t p, int64_t q)
        {
            if (q <= 0) return { false, Value() };
            auto [numOk, numRoot] = getExactIntRoot(num, q);
            if (!numOk) return { false, Value() };
            auto [denOk, denRoot] = getExactIntRoot(den, q);
            if (!denOk) return { false, Value() };
            if (p >= 0) {
                Fraction result = Fraction(numRoot, denRoot).pow(p);
                return { true, Value::fromFraction(result) };
            }
            else {
                Fraction result = Fraction(denRoot, numRoot).pow(-p);
                return { true, Value::fromFraction(result) };
            }
        }
    public:
        Value() : as_bits(QNAN | TAG_NONE) {}
        Value(double val) : as_bits(QNAN | TAG_NONE) { *this = fromFloat(val); }
        Value(int val) : as_bits(INT32_MASK | static_cast<uint32_t>(val)) {}
        Value(bool val) : as_bits(val ? (QNAN | TAG_TRUE) : (QNAN | TAG_FALSE)) {}
        Value(Obj* obj) : as_bits(obj ? (SIGN_BIT | QNAN | reinterpret_cast<uint64_t>(obj)) : (QNAN | TAG_NONE)) { 
            if (obj) obj->refCount++; 
        }

        Value(const Value& other) : as_bits(other.as_bits) {
            if (isObj()) asObj()->refCount++;
        }

        Value(Value&& other) noexcept : as_bits(other.as_bits) {
            other.as_bits = QNAN | TAG_NONE;
        }

        Value& operator=(const Value& other) {
            if (this == &other) return *this;
            if (other.isObj()) other.asObj()->refCount++;
            if (isObj()) {
                Obj* obj = asObj();
                if (--obj->refCount == 0) GcHeap::get().freeObj(obj);
            }
            as_bits = other.as_bits;
            return *this;
        }

        Value& operator=(Value&& other) noexcept {
            if (this == &other) return *this;
            if (isObj()) {
                Obj* obj = asObj();
                if (--obj->refCount == 0) GcHeap::get().freeObj(obj);
            }
            as_bits = other.as_bits;
            other.as_bits = QNAN | TAG_NONE;
            return *this;
        }

        ~Value() {
            if (isObj()) {
                Obj* obj = asObj();
                if (--obj->refCount == 0) GcHeap::get().freeObj(obj);
            }
        }
        
        Value(std::string val) : as_bits(QNAN | TAG_NONE) { *this = fromObj(internString(val)); }
        Value(const char* val) : as_bits(QNAN | TAG_NONE) { *this = fromObj(internString(std::string(val))); }
        Value(Complex val) : as_bits(QNAN | TAG_NONE) { *this = fromObj(GcHeap::get().allocate<ObjComplex>(std::move(val))); }
        Value(RealMatrix val) : as_bits(QNAN | TAG_NONE) {
            if (val.getRows() * val.getCols() == 0) val = RealMatrix(0, 0);
            *this = fromObj(GcHeap::get().allocate<ObjRealMatrix>(std::move(val)));
        }
        Value(ComplexMatrix val) : as_bits(QNAN | TAG_NONE) {
            if (val.getRows() * val.getCols() == 0) val = ComplexMatrix(0, 0);
            *this = fromObj(GcHeap::get().allocate<ObjComplexMatrix>(std::move(val)));
        }
        Value(BigInt val) : as_bits(QNAN | TAG_NONE) {
            try {
                int64_t v = val.toInt64();
                if (v >= -2147483648LL && v <= 2147483647LL) {
                    *this = fromInt32(static_cast<int32_t>(v));
                    return;
                }
            } catch (...) {}
            *this = fromObj(GcHeap::get().allocate<ObjBigInt>(std::move(val)));
        }
        Value(Fraction val) : as_bits(QNAN | TAG_NONE) { *this = fromObj(GcHeap::get().allocate<ObjFraction>(std::move(val))); }
        Value(SymMatrix val) : as_bits(QNAN | TAG_NONE) {
            if (val.getRows() * val.getCols() == 0) val = SymMatrix(0, 0);
            *this = fromObj(GcHeap::get().allocate<ObjSymMatrix>(std::move(val)));
        }
        Value(SymExpr val);
        
        bool isInstance() const { return isObjType(ObjType::INSTANCE); }
        bool isClass() const { return isObjType(ObjType::CLASS); }
        bool isComplex() const { return isObjType(ObjType::COMPLEX); }
        bool isSymbolic() const { return isObjType(ObjType::SYMBOLIC); }
        bool isType() const { return isObjType(ObjType::TYPE_DEF); }
        bool isSlice() const { return isObjType(ObjType::SLICE); }
        bool isSpread() const { return isObjType(ObjType::SPREAD); }
        bool isTask() const { return isObjType(ObjType::TASK); }

        SymExpr asSymbolic() const;

        ObjInstance* asInstance() const;

        bool isSuperProxy() const { return isObjType(ObjType::SUPER_PROXY); }
        ObjSuper* asSuperProxy() const;
        static Value makeSuperProxy(ObjInstance* inst, ObjClass* parent);

        ObjSlice* asSlice() const;

        static Value fromFraction(const Fraction& f) {
            if (f.getDen() == BigInt(1)) return Value(f.getNum());
            return Value(f);
        }

        ObjClosure* asFunction() const;

        bool isFunctionClosure() const { return isObjType(ObjType::CLOSURE); }
        bool isString() const { return isObjType(ObjType::STRING); }
        ObjString* asObjString() const {
            if (isString()) return static_cast<ObjString*>(asObj());
            JC2_THROW(TypeError, "Expected a string.");
        }

        const std::string& asString() const {
            return asObjString()->str;
        }

        static Value none() { return Value(); }
        static Value uninit() { Value v; v.as_bits = QNAN | TAG_UNINIT; return v; }

        double asFloat() const {
            if (isNumber()) return asNumber();
            if (isObjType(ObjType::BIGINT)) return static_cast<ObjBigInt*>(asObj())->num.toFloat();
            if (isObjType(ObjType::FRACTION)) return static_cast<ObjFraction*>(asObj())->frac.toFloat();
            JC2_THROW(TypeError, "Expected a real number.");
        }

        Complex asComplex() const {
            if (isObjType(ObjType::COMPLEX)) return static_cast<ObjComplex*>(asObj())->comp;
            if (isNumber()) return Complex(asNumber());
            if (isObjType(ObjType::BIGINT)) return Complex(static_cast<ObjBigInt*>(asObj())->num.toFloat());
            if (isObjType(ObjType::FRACTION)) return Complex(static_cast<ObjFraction*>(asObj())->frac.toFloat());
            JC2_THROW(TypeError, "Expected a number or complex.");
        }

        BigInt asBigInt() const {
            if (isInt32()) return BigInt(asInt32());
            if (isBool()) return BigInt(asBool() ? 1 : 0);
            if (isObjType(ObjType::BIGINT)) return static_cast<ObjBigInt*>(asObj())->num;
            if (isFloat()) {
                double val = asFloatRaw();
                if (std::abs(val) > 9.22337e18) {
                    JC2_THROW(MathError, "Value too massively large to be safely converted to an exact layout integer.");
                }
                return BigInt(static_cast<int64_t>(std::round(val)));
            }
            if (isObjType(ObjType::FRACTION)) {
                const auto& f = static_cast<ObjFraction*>(asObj())->frac;
                if (f.getDen() == BigInt(1)) return f.getNum();
                JC2_THROW(TypeError, "Fraction is not an integer (" + f.toString() + ").");
            }
            JC2_THROW(TypeError, "Expected an integer.");
        }

        bool isBigInt() const { return isObjType(ObjType::BIGINT); }

        RealMatrix asRealMatrix() const {
            if (isObjType(ObjType::REAL_MATRIX)) return static_cast<ObjRealMatrix*>(asObj())->mat;
            JC2_THROW(TypeError, "Expected a real matrix.");
        }

        ComplexMatrix asComplexMatrix() const {
            if (isObjType(ObjType::COMPLEX_MATRIX)) return static_cast<ObjComplexMatrix*>(asObj())->mat;
            if (isObjType(ObjType::REAL_MATRIX)) {
                const RealMatrix& m = static_cast<ObjRealMatrix*>(asObj())->mat;
                // 按下标访问器逐格填充。矩阵在本版统一为列主序，而这里原先按行主序组装 flat
                // 再交给 ComplexMatrix(rows, cols, flat)，两套约定不一致 => 复数矩阵整体被转置一次，
                // 于是实数矩阵的整数幂统统变成 (A^n)^T（B^1 都不等于 B）。
                ComplexMatrix cm(m.getRows(), m.getCols());
                for (int r = 0; r < m.getRows(); ++r) {
                    for (int cc = 0; cc < m.getCols(); ++cc) cm(r, cc) = Complex(m(r, cc));
                }
                return cm;
            }
            errExpectMatrix();
        }

        bool isSymMatrix() const { return isObjType(ObjType::SYM_MATRIX); }

        SymMatrix asSymMatrix() const {
            if (isObjType(ObjType::SYM_MATRIX)) return static_cast<ObjSymMatrix*>(asObj())->mat;
            if (isObjType(ObjType::REAL_MATRIX)) {
                const RealMatrix& m = static_cast<ObjRealMatrix*>(asObj())->mat;
                std::vector<SymExpr> flat(m.getRows() * m.getCols());
                for (int r = 0; r < m.getRows(); ++r) {
                    for (int c = 0; c < m.getCols(); ++c) {
                        flat[c * m.getRows() + r] = SymExpr(m(r, c));
                    }
                }
                return SymMatrix(m.getRows(), m.getCols(), flat);
            }
            if (isObjType(ObjType::COMPLEX_MATRIX)) {
                const ComplexMatrix& m = static_cast<ObjComplexMatrix*>(asObj())->mat;
                std::vector<SymExpr> flat(m.getRows() * m.getCols());
                for (int r = 0; r < m.getRows(); ++r) {
                    for (int c = 0; c < m.getCols(); ++c) {
                        flat[c * m.getRows() + r] = SymExpr(m(r, c));
                    }
                }
                return SymMatrix(m.getRows(), m.getCols(), flat);
            }
            errExpectMatrix();
        }

        // ==========================================
        // 统一哈希判定 (The One and Only Hashability)
        // ==========================================
        bool isHashable() const;

        // ==========================================
        // 统一真值判定 (The One and Only Truthiness)
        // ==========================================
        bool truthy() const;

        // ==========================================
        // 统一相等判定 (The One and Only Equality)
        // ==========================================
        static bool equals(const Value& lhs, const Value& rhs);

        std::string typeName() const;
        Value operator~() const;
        Value operator-() const;

        friend Value operator+(const Value& lhs, const Value& rhs);

        friend Value operator-(const Value& lhs, const Value& rhs);

        friend Value operator*(const Value& lhs, const Value& rhs);

        friend Value operator/(const Value& lhs, const Value& rhs);

        friend Value operator^(const Value& lhs, const Value& rhs);

        friend Value operator%(const Value& lhs, const Value& rhs);

        friend bool operator<(const Value& lhs, const Value& rhs);
        friend bool operator<=(const Value& lhs, const Value& rhs);
        friend bool operator>(const Value& lhs, const Value& rhs);
        friend bool operator>=(const Value& lhs, const Value& rhs);

        friend std::ostream& operator<<(std::ostream& os, const Value& val);

        friend Value operator&(const Value& lhs, const Value& rhs);
        friend Value operator|(const Value& lhs, const Value& rhs);
        friend Value bitXor(const Value& lhs, const Value& rhs);
        friend Value operator<<(const Value& lhs, const Value& rhs);
        friend Value operator>>(const Value& lhs, const Value& rhs);

        std::string toString() const;

        std::string toRepr() const;

        IndexRange parseIndex(int dimSize, bool noThrow = false) const;
    }; // class Value

    struct PropertyDescriptor {
        Value val;
        bool is_const = false;
        bool is_local = false;
        bool is_abstract = false;   // ★ 抽象方法标记（trait 契约）
        bool is_static = false;     // ★ 静态成员：只住类袋子，实例沿类链查找时跳过
        bool is_field_decl = false; // ★ 字段声明登记（只有标志、没有值）：供成员编号使用，
                                    //   对类与实例都不可见，也不参与 const 检查
    };

    struct ObjClass : public Obj {
        uint64_t classId;
        std::string name;
        ObjClass* parent = nullptr;
        // Generic buffer provider protocol (see services/buffer_service.h).
        // Stored as void* in the core so Value.h does not depend on the C ABI.
        void* bufferProvider = nullptr;
        // ★ 类袋子分两张表（docs/OOP_MODEL_DESIGN.md §2.6 / §六 统一写规则）：
        //   properties —— static 域（可写）+ 字段声明登记（只带标志）；
        //   members    —— 实例成员模板（方法、抽象方法），类定义完成后只读。
        //   `C.名字 = 值` 只写 static 域：命中就覆盖、const 就拒、没命中就新建；
        //   写不到 members，所以 `K.cm = 22` 是在 static 域里新建一个 cm，而不是
        //   把同名的方法模板顶掉。
        std::unordered_map<std::string, PropertyDescriptor> properties;
        std::unordered_map<std::string, PropertyDescriptor> members;
        // ★ 本类自身的私有属性，键是**纯名字**，不带 classId；方法模板与 static 混存，
        //   由 is_static / is_field_decl 区分。私有属性按「声明它的类」分组存放：
        //   `properties`/`members` 只放公开属性，一个类的私有属性只属于它自己，查私有时
        //   由 VM 沿候选 owner 链到各自表里取。这样键里不再嵌进程内自增的 classId，
        //   快照、反射、槽位编号都不再受它影响。
        std::unordered_map<std::string, PropertyDescriptor> privateMembers;
        // ★ 生命周期钩子单独存放，不占类成员表的键位：
        //   initFn      —— 用户写的 `init`（编译期改名为 <init>）
        //   finalizeFn  —— 用户写的 `finalize`（编译期改名为 <finalize>）
        //   fieldInitFn —— 字段默认值初始化器（IRBuilder 合成，见 JC2_FIELD_INIT_NAME）
        //   它们的 val 为 none() 表示「本类没有定义」，查找沿 parent 链取第一个非空的。
        //   fieldInitFn 是**按声明类**执行的：不随 trait 平铺进宿主，否则会在构造时
        //   与该 trait 自己那份重复执行（同一个初始化器跑两次）。
        PropertyDescriptor initFn;
        PropertyDescriptor finalizeFn;
        PropertyDescriptor fieldInitFn;
        bool hasInit() const { return initFn.val.isFunctionClosure(); }
        bool hasFinalize() const { return finalizeFn.val.isFunctionClosure(); }
        bool hasFieldInit() const { return fieldInitFn.val.isFunctionClosure(); }
        ObjClosure* findInitUp() const {
            for (const ObjClass* c = this; c; c = c->parent)
                if (c->hasInit()) return c->initFn.val.asFunction();
            return nullptr;
        }
        ObjClosure* findFinalizeUp(ObjClass** ownerOut = nullptr) const {
            for (const ObjClass* c = this; c; c = c->parent) {
                if (c->hasFinalize()) {
                    if (ownerOut) *ownerOut = const_cast<ObjClass*>(c);
                    return c->finalizeFn.val.asFunction();
                }
            }
            return nullptr;
        }
        const PropertyDescriptor* ownPrivate(const std::string& n) const {
            auto it = privateMembers.find(n);
            return it == privateMembers.end() ? nullptr : &it->second;
        }
        PropertyDescriptor* ownPrivateMut(const std::string& n) {
            auto it = privateMembers.find(n);
            return it == privateMembers.end() ? nullptr : &it->second;
        }
        bool is_native = false;
        bool isTrait = false;                // ★ trait 标记
        bool is_frozen = false;              // ★ trait 定义后冻结
        std::vector<ObjClass*> traits;       // ★ 组合的 trait（含继承，已平铺）
        std::unordered_set<std::string> ownMembers;  // ★ 自身定义的成员名（区别于 trait 复制的）

        // ★ 实例成员编号表（docs/OOP_MODEL_DESIGN.md §六 第 8 步）：类定义时按声明顺序给
        //   实例成员（方法 + 字段声明）编号，供"实例扁平槽位"使用。父类与 trait 的编号在
        //   INHERIT / WITH_TRAIT 处平铺进来，祖先在前、自身在后。
        std::vector<std::string> slotNames;
        std::unordered_map<std::string, int> slotIndex;
        void inheritSlotsFrom(const ObjClass* src) {
            if (!src) return;
            for (size_t i = 0; i < src->slotNames.size(); ++i) {
                const std::string& n = src->slotNames[i];
                if (slotIndex.find(n) == slotIndex.end()) {
                    slotIndex.emplace(n, static_cast<int>(slotNames.size()));
                    slotNames.push_back(n);
                }
            }
        }
        int internSlot(const std::string& memberName) {
            auto it = slotIndex.find(memberName);
            if (it != slotIndex.end()) return it->second;
            int idx = static_cast<int>(slotNames.size());
            slotNames.push_back(memberName);
            slotIndex.emplace(memberName, idx);
            return idx;
        }
        int slotOf(const std::string& memberName) const {
            auto it = slotIndex.find(memberName);
            return it == slotIndex.end() ? -1 : it->second;
        }
        std::function<Value(const std::vector<Value>&)> native_allocator;
        ObjClass() { 
            static uint64_t nextId = 1;
            classId = nextId++;
            type = ObjType::CLASS; 
        }
        // ★ 回收前的统一清理：漏掉任何一张持有 Value 的表，那些 Value 就会拖到对象内存
        //   真正释放时才 releaseObj，而那时被引用的对象可能已经被回收（sweep 之后再触碰
        //   就是 use-after-free）。私有表与生命周期槽位必须一并清。
        void clearTotal() override {
            properties.clear();
            members.clear();
            privateMembers.clear();
            initFn = PropertyDescriptor{};
            finalizeFn = PropertyDescriptor{};
            fieldInitFn = PropertyDescriptor{};
        }

        // ---- 类袋子的成员查找 ----------------------------------------------------
        // 沿 parent 链找 static 域（trait 成员在组合时就已复制进宿主的这两张表，
        // 所以只走 parent 链就够，见 conformsTo 的注释）。
        const PropertyDescriptor* findStatic(const std::string& memberName) const {
            for (const ObjClass* c = this; c; c = c->parent) {
                auto it = c->properties.find(memberName);
                if (it != c->properties.end()) return &it->second;
            }
            return nullptr;
        }
        PropertyDescriptor* findStaticMut(const std::string& memberName) {
            for (ObjClass* c = this; c; c = c->parent) {
                auto it = c->properties.find(memberName);
                if (it != c->properties.end()) return &it->second;
            }
            return nullptr;
        }
        // 只查本类（不爬 parent 链）：需要"这一级有没有这个名字"的地方用它。
        const PropertyDescriptor* ownMember(const std::string& memberName) const {
            auto mit = members.find(memberName);
            if (mit != members.end()) return &mit->second;
            auto pit = properties.find(memberName);
            return pit == properties.end() ? nullptr : &pit->second;
        }
        PropertyDescriptor* ownMemberMut(const std::string& memberName) {
            auto mit = members.find(memberName);
            if (mit != members.end()) return &mit->second;
            auto pit = properties.find(memberName);
            return pit == properties.end() ? nullptr : &pit->second;
        }
        // 两张表都找（内部成员解析、super、序列化等需要看到实例成员模板的地方）
        const PropertyDescriptor* findMember(const std::string& memberName) const {
            for (const ObjClass* c = this; c; c = c->parent) {
                auto mit = c->members.find(memberName);
                if (mit != c->members.end()) return &mit->second;
                auto pit = c->properties.find(memberName);
                if (pit != c->properties.end()) return &pit->second;
            }
            return nullptr;
        }
        PropertyDescriptor* findMemberMut(const std::string& memberName) {
            for (ObjClass* c = this; c; c = c->parent) {
                auto mit = c->members.find(memberName);
                if (mit != c->members.end()) return &mit->second;
                auto pit = c->properties.find(memberName);
                if (pit != c->properties.end()) return &pit->second;
            }
            return nullptr;
        }

        // ★ 类型从属判定（全引擎唯一权威）：本类是否就是 target，或经由「祖先类链 /
        //   trait 组合」达成 target。
        //   为什么要单独一个函数：trait 的成员会被 applyTrait 复制进消费类的成员表，
        //   所以**成员查找**只走 parent 链就够了；但「实例是不是某个类型」必须把 trait
        //   也算进去，否则 `class B with A` 的实例既不 ∈ A，也不能赋给 A 类型的变量/参数，
        //   而 isinstance() 又会说是——同一件事在多处各写一遍 parent 链必然对不齐。
        //   traits 表由 applyTrait 经 flattenTrait 写入，已经包含祖先 trait 且去重
        //   （全工程只有 VM.cpp 的 applyTrait 一处写它），所以这里两层循环就够：
        //   零分配，与组合顺序无关，也不需要 visited 集合。
        bool conformsTo(const ObjClass* target) const {
            if (!target) return false;
            for (const ObjClass* c = this; c; c = c->parent) {
                if (c == target) return true;
                for (const ObjClass* t : c->traits) {
                    if (t == target) return true;
                }
            }
            return false;
        }
    };

    struct ObjTypeDef : public Obj {
        std::vector<std::variant<BuiltinType, ObjClass*>> types;
        mutable std::string cached_name;
        std::string identity_key;  // ★ interning 键：按指针/枚举值，区分同名类
        // ★ 可调用类型的转换回调（call/invoke 直接调用，不再查同名函数）
        std::function<Value(const std::vector<Value>&)> converter;
        std::set<int> converterArity;
        std::vector<std::string> converterParamNames;
        std::string converterRestName;                 // ★ 位置收集名（裸名，空 = 无）
        std::vector<std::string> converterKwargNames;  // ★ 仅关键字名
        std::string converterKwargsName;               // ★ 关键字收集名（裸名，空 = 无）
        int converterKwargDefaultCount = 0;            // ★ 仅关键字后 N 个有默认值
        ObjTypeDef() { type = ObjType::TYPE_DEF; }
        ~ObjTypeDef() override {
            if (!identity_key.empty()) g_internedTypes.erase(identity_key);
        }

        static std::string computeIdentityKey(const std::vector<std::variant<BuiltinType, ObjClass*>>& types) {
            std::string res = "";
            for (const auto& t : types) {
                if (std::holds_alternative<BuiltinType>(t)) {
                    res += "b:" + std::to_string(static_cast<int>(std::get<BuiltinType>(t))) + ";";
                } else {
                    res += "c:" + std::to_string(reinterpret_cast<uintptr_t>(std::get<ObjClass*>(t))) + ";";
                }
            }
            return res;
        }
        
        void normalize() {
            std::sort(types.begin(), types.end(), [](const auto& a, const auto& b) {
                if (a.index() != b.index()) return a.index() < b.index();
                if (std::holds_alternative<BuiltinType>(a)) return std::get<BuiltinType>(a) < std::get<BuiltinType>(b);
                return std::get<ObjClass*>(a) < std::get<ObjClass*>(b);
            });
            types.erase(std::unique(types.begin(), types.end()), types.end());
        }

        static std::string computeName(const std::vector<std::variant<BuiltinType, ObjClass*>>& types) {
            if (types.empty()) return "never";
            std::string res = "";
            for (size_t i = 0; i < types.size(); ++i) {
                if (i > 0) res += " | ";
                if (std::holds_alternative<BuiltinType>(types[i])) {
                    switch (std::get<BuiltinType>(types[i])) {
                        case BuiltinType::ANY: res += "any"; break;
                        case BuiltinType::INT: res += "int"; break;
                        case BuiltinType::FLOAT: res += "float"; break;
                        case BuiltinType::STRING: res += "string"; break;
                        case BuiltinType::BOOL: res += "bool"; break;
                        case BuiltinType::NONE_TYPE: res += "none_type"; break;
                        case BuiltinType::LIST: res += "list"; break;
                        case BuiltinType::DICT: res += "dict"; break;
                        case BuiltinType::SET: res += "set"; break;
                        case BuiltinType::FRACTION: res += "fraction"; break;
                        case BuiltinType::COMPLEX: res += "complex"; break;
                        case BuiltinType::SYMBOLIC: res += "symbolic"; break;
                        case BuiltinType::REALMAT: res += "realmatrix"; break;
                        case BuiltinType::COMPLEXMAT: res += "complexmatrix"; break;
                        case BuiltinType::SYMMAT: res += "symmatrix"; break;
                        case BuiltinType::FUNC: res += "function"; break;
                        case BuiltinType::CLASS: res += "class_type"; break;
                        case BuiltinType::INSTANCE: res += "instance"; break;
                        case BuiltinType::NAMESPACE: res += "namespace_type"; break;
                        case BuiltinType::CUSTOM_CLASS: res += "custom_class"; break;
                        case BuiltinType::TYPE_DEF: res += "type"; break;
                        case BuiltinType::SLICE: res += "slice"; break;
                        case BuiltinType::TASK: res += "task"; break;
                        default: res += "unknown"; break;
                    }
                } else {
                    ObjClass* cls = std::get<ObjClass*>(types[i]);
                    res += cls->name.empty() ? "<anonymous class>" : cls->name;
                }
            }
            return res;
        }

        std::string name() const {
            if (!cached_name.empty()) return cached_name;
            cached_name = computeName(types);
            return cached_name;
        }
    };

    inline ObjTypeDef* internType(std::vector<std::variant<BuiltinType, ObjClass*>> types) {
        std::sort(types.begin(), types.end(), [](const auto& a, const auto& b) {
            if (a.index() != b.index()) return a.index() < b.index();
            if (std::holds_alternative<BuiltinType>(a)) return std::get<BuiltinType>(a) < std::get<BuiltinType>(b);
            return std::get<ObjClass*>(a) < std::get<ObjClass*>(b);
        });
        types.erase(std::unique(types.begin(), types.end()), types.end());
        
        std::string key = ObjTypeDef::computeIdentityKey(types);
        auto it = g_internedTypes.find(key);
        if (it != g_internedTypes.end()) {
            return it->second;
        }
        
        ObjTypeDef* td = GcHeap::get().allocate<ObjTypeDef>();
        td->types = std::move(types);
        td->identity_key = key;
        td->cached_name = ObjTypeDef::computeName(td->types);
        g_internedTypes[key] = td;
        return td;
    }

    // ★ 甲重构的目标类型：属性标志查询结果**按值返回**，不含 Value、也不用任何 scratch 成员。
    struct PropFlags {
        bool is_const = false;
        bool is_local = false;
        bool is_abstract = false;
        bool is_static = false;
        bool is_field_decl = false;
    };

    struct ObjInstance : public Obj {
        ObjClass* classDef = nullptr;
        
        std::any nativeData;
        void* c_nativeData = nullptr;
        void (*c_nativeDtor)(void*) = nullptr;
        void* (*c_nativeClone)(void*) = nullptr;
        Value (*c_nativeNext)(ObjInstance*) = nullptr;
        bool is_frozen = false;
        bool is_finalized = false;
        mutable bool is_hashable_cached = false;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjInstance() { type = ObjType::INSTANCE; }
        void checkModify() const { if (is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen Instance."); }

        // ★ 实例袋子的统一访问器（docs/OOP_MODEL_DESIGN.md §六 第 8 步）：
        //   公开属性先按类上的编号表进**扁平槽位**（O(1) 下标，无字符串哈希、无 map 节点），
        //   编号表里没有的（运行期新挂的属性）落**溢出表**；私有属性单独按声明类分组
        //   （见下方 privateMembers），既不进槽位编号表，也不与公开属性混存，
        //   成员的 is_const / is_local 仍是**类**的性质，读的时候现取类里那份。
        using PropMap = std::unordered_map<std::string, PropertyDescriptor>;
        PropMap properties;                 // 溢出表 / 原生实例的存放地
        // ★ 私有属性按「声明它的类」分组：外层键是声明类，内层键是纯名字。
        //   私有属性不进槽位编号表（槽位只服务公开属性），因此不存在"同一属性既在槽位
        //   又在溢出表"的重复计数问题，私有/公开的标志也不会互相污染。
        std::unordered_map<const ObjClass*, PropMap> privateMembers;
        const PropertyDescriptor* findPrivate(const ObjClass* owner, const std::string& name) const {
            if (!owner) return nullptr;
            auto it = privateMembers.find(owner);
            if (it == privateMembers.end()) return nullptr;
            auto mit = it->second.find(name);
            return mit == it->second.end() ? nullptr : &mit->second;
        }
        PropertyDescriptor* findPrivateMut(const ObjClass* owner, const std::string& name) {
            if (!owner) return nullptr;
            auto it = privateMembers.find(owner);
            if (it == privateMembers.end()) return nullptr;
            auto mit = it->second.find(name);
            return mit == it->second.end() ? nullptr : &mit->second;
        }
        bool hasPrivate(const ObjClass* owner, const std::string& name) const {
            return findPrivate(owner, name) != nullptr;
        }
        bool ownStoragePrivate(const ObjClass* owner, const std::string& name,
                               Value*& valOut, PropFlags& flagsOut) {
            PropertyDescriptor* d = findPrivateMut(owner, name);
            if (!d) return false;
            valOut = &d->val;
            flagsOut = toFlags(*d);
            return true;
        }
        void putPrivate(const ObjClass* owner, const std::string& name, const Value& v, bool isConst) {
            privateMembers[owner][name] = PropertyDescriptor{ v, isConst, true };
        }
        template <typename Fn>
        void forEachPrivate(Fn&& fn) const {
            for (const auto& [owner, table] : privateMembers) {
                for (const auto& [name, desc] : table) fn(owner, name, desc);
            }
        }
        size_t privateSize() const {
            size_t n = 0;
            for (const auto& [owner, table] : privateMembers) n += table.size();
            return n;
        }
        mutable Value* slots = nullptr;             // 脚本类实例的扁平槽位
        mutable uint64_t slotsOwned = 0;            // 前 64 个槽位哪些已被赋值
        mutable uint64_t* slotsOwnedBig = nullptr;  // 超过 64 个槽位时的位图（惰性）
        mutable bool initDone = false;
        static constexpr int SLOT_INLINE = 64;

        bool slotMode() const { return classDef && !classDef->is_native && !classDef->slotNames.empty(); }
        // 在构造实例、设好 classDef 之后调用一次：把扁平槽位按编号表开出来。
        // const 下也会惰性补齐（访问器是 const 的，槽位是缓存而非可见状态）。
        void initSlots() const {
            if (initDone) return;
            initDone = true;
            if (!slotMode()) return;
            const size_t n = classDef->slotNames.size();
            slots = new Value[n];
            if (n > SLOT_INLINE) slotsOwnedBig = new uint64_t[(n + 63) / 64]();
        }
        // 按名字登记："槽位下标 + 用哪个位图"
        bool slotLookup(const std::string& k, int& idx, uint64_t*& word, uint64_t& bit) const {
            if (!slotMode()) return false;
            initSlots();
            int i = classDef->slotOf(k);
            if (i < 0) return false;
            idx = i;
            if (i < SLOT_INLINE) {
                word = &slotsOwned;
            } else {
                word = slotsOwnedBig + (i / 64);   // 按绝对下标分字，与 insertSlot 和位图分配大小一致
                if (!word) return false;
            }
            bit = 1ull << (i % 64);
            return true;
        }
        bool slotLookupMut(const std::string& k, int& idx, uint64_t*& word, uint64_t& bit) {
            if (!slotMode()) return false;
            initSlots();
            int i = classDef->slotOf(k);
            if (i < 0) return false;
            idx = i;
            if (i < SLOT_INLINE) {
                word = &slotsOwned;
            } else {
                if (!slotsOwnedBig) {
                    size_t nwords = static_cast<size_t>(classDef->slotNames.size() + 63) / 64;
                    slotsOwnedBig = new uint64_t[nwords]();
                }
                word = slotsOwnedBig + (i / 64);   // 按绝对下标分字，与 insertSlot 和位图分配大小一致
            }
            bit = 1ull << (i % 64);
            return true;
        }
        // 槽位命中时，标志取类上那份（先看模板表，再看 static 域，含继承链）
        const PropertyDescriptor* classMember(const std::string& k) const {
            for (const ObjClass* c = classDef; c; c = c->parent) {
                auto mit = c->members.find(k);
                if (mit != c->members.end()) return &mit->second;
                auto it = c->properties.find(k);
                if (it != c->properties.end()) return &it->second;
            }
            return nullptr;
        }

        // ---- 读 ------------------------------------------------------------------
        bool ownHas(const std::string& k) const {
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookup(k, idx, word, bit)) return (*word & bit) != 0;
            return properties.find(k) != properties.end();
        }
        static PropFlags toFlags(const PropertyDescriptor& d) {
            PropFlags f;
            f.is_const = d.is_const; f.is_local = d.is_local; f.is_abstract = d.is_abstract;
            f.is_static = d.is_static; f.is_field_decl = d.is_field_decl;
            return f;
        }
        // ★ 甲：解析**真实存储**——槽位命中给 &slots[idx]，溢出表命中给 &it->second.val。
        //   不复制 Value、不写任何成员；写路径可直接写回真实存储（旧 ownFlags 返回 scratch 副本，
        //   导致 const_cast<PropertyDescriptor*>(pd)->val = val 写到副本上：丢写）。
        bool ownStorage(const std::string& k, Value*& valOut, PropFlags& flagsOut) {
            auto it = properties.find(k);
            if (it != properties.end()) { valOut = &it->second.val; flagsOut = toFlags(it->second); return true; }
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookup(k, idx, word, bit) && (*word & bit)) {
                if (const PropertyDescriptor* cm = classMember(k)) {
                    valOut = &slots[idx]; flagsOut = toFlags(*cm); return true;
                }
            }
            return false;
        }
        // ★ 新 API（甲）：按值返回标志，不复制 Value、不写任何成员。
        PropFlags propFlags(const std::string& k) const {
            auto it = properties.find(k);
            if (it != properties.end()) return toFlags(it->second);
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookup(k, idx, word, bit) && (*word & bit)) {
                if (const PropertyDescriptor* cm = classMember(k)) return toFlags(*cm);
            }
            return PropFlags{};
        }
        const Value* ownGet(const std::string& k) const {
            auto it = properties.find(k);
            if (it != properties.end()) return &it->second.val;
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookup(k, idx, word, bit) && (*word & bit)) return &slots[idx];
            return nullptr;
        }
        Value* ownGetMut(const std::string& k) {
            auto it = properties.find(k);
            if (it != properties.end()) return &it->second.val;
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookupMut(k, idx, word, bit) && (*word & bit)) return &slots[idx];
            return nullptr;
        }
        // 写入：槽位命中就地存值（标志仍归类），否则进溢出表
        void ownPut(const std::string& k, const Value& v, bool isConst, bool isLocal) {
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookupMut(k, idx, word, bit)) {
                slots[idx] = v;
                *word |= bit;
                if (isConst || isLocal) {
                    // 带标志的成员在溢出表里留一份（标志不在槽位上）
                    properties[k] = { v, isConst, isLocal };
                } else {
                    // 字段声明登记（值为 none、只带标志）到这里就完成使命：
                    // 留着它会让 ownGet 读到 none，把真正的槽位值挡在后面。
                    auto pit = properties.find(k);
                    if (pit != properties.end() && !pit->second.is_const && !pit->second.is_local) {
                        properties.erase(pit);
                    }
                }
                return;
            }
            properties[k] = { v, isConst, isLocal };
        }
        // 按槽位下标直接写入（构造快照用；调用方保证下表有效）
        void insertSlot(int idx, const Value& v) {
            initSlots();
            if (!slots || idx < 0 || idx >= static_cast<int>(classDef->slotNames.size())) return;
            slots[idx] = v;
            if (idx < SLOT_INLINE) {
                slotsOwned |= (1ull << idx);
            } else {
                if (!slotsOwnedBig) {
                    slotsOwnedBig = new uint64_t[(classDef->slotNames.size() + 63) / 64]();
                }
                slotsOwnedBig[idx / 64] |= (1ull << (idx % 64));
            }
        }
        // 把类上的一个实例成员补进本实例的槽位（快照之后类上新增的成员走这条路）
        void putToClassSlot(const std::string& k, const Value& v) {
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookupMut(k, idx, word, bit)) {
                slots[idx] = v;
                *word |= bit;
            }
        }
        // 就地改一个已存在成员的标志（只有 DEFINE_PROP_CONST 会用到）
        void ownFlagSet(const std::string& k, bool isConst, bool isLocal) {
            const Value* v = ownGet(k);
            if (v) properties[k] = { *v, isConst, isLocal };
        }
        // 迭代：槽位与溢出表统一成回调，调用方不再直接碰容器
        size_t ownSize() const {
            size_t n = properties.size();
            if (slotMode()) {
                // ★ 必须与 ownForEach 同口径：私有/常量成员在 ownPut 里既落槽位、又在
                //   溢出表留一份带标志的镜像，而 ownForEach 会跳过"溢出表里已有同名"的
                //   槽位。原先这里用 popcount 把那些槽位也算进去，于是 ownSize 比实际
                //   产出的成员数多，序列化器先写 ownSize 再按 ownForEach 写条目，加载器
                //   就会多读一条直到越界：带 const 属性或私有属性的类存盘后读不回来
                //   （IOError: Failed to read bytecode data）。
                const int total = static_cast<int>(classDef->slotNames.size());
                for (int i = 0; i < total; ++i) {
                    const uint64_t* word = (i < SLOT_INLINE) ? &slotsOwned : slotsOwnedBig;
                    if (!word) break;
                    if (!(*word & (1ull << (i % 64)))) continue;
                    if (properties.find(classDef->slotNames[static_cast<size_t>(i)]) != properties.end()) continue;
                    ++n;
                }
            }
            return n;
        }
        template <typename Fn>
        void ownForEach(Fn&& fn) const {
            if (slotMode()) {
                const int total = static_cast<int>(classDef->slotNames.size());
                for (int i = 0; i < total; ++i) {
                    const uint64_t* word = (i < SLOT_INLINE) ? &slotsOwned : slotsOwnedBig;
                    if (!word) break;
                    if (!(*word & (1ull << (i % 64)))) continue;
                    const std::string& k = classDef->slotNames[static_cast<size_t>(i)];
                    if (properties.find(k) != properties.end()) continue; // 溢出表里那份单独走
                    // ★ 标志必须取自类模板：槽位里只存值，成员是否 const / 私有 /
                    //   只是字段声明登记，都是**类**的性质。早期这里硬编码成
                    //   { slots[i], false, false }，只要某个带标志的成员落进槽位却没镜像
                    //   到溢出表，is_local / is_const 就会被报成 false —— getFields 与
                    //   print 会把私有属性当公开属性列出来，const 保护也会失效。
                    //   私有属性现在单独按声明类存放、不进槽位，但公开 const 属性仍走这里，
                    //   所以标志必须照旧从类模板取。
                    PropertyDescriptor pd;
                    if (const PropertyDescriptor* cm = classMember(k)) pd = *cm;
                    pd.val = slots[i];
                    pd.is_field_decl = false; // 槽位里这份是真实值，不是「只写名字」的声明登记
                    pd.is_static = false;     // static 只住类袋子，不会出现在实例槽位
                    fn(k, pd);
                }
            }
                        for (const auto& kv : properties) fn(kv.first, kv.second);
        }
        PropMap&                ownItems()                          { return properties; }
        const PropMap&          ownItems() const                    { return properties; }
        void clear() override { clearProperties(); }
        void clearTotal() override;

        void removeProperty(const std::string& key) {
            checkModify();
            const PropFlags pf = propFlags(key);
            if (!ownHas(key) || pf.is_local) errKeyNotFound(key);
            if (pf.is_const) errDeleteConstProp(key);
            eraseMember(key);
        }

        void discardProperty(const std::string& key) {
            checkModify();
            const PropFlags pf = propFlags(key);
            if (ownHas(key) && !pf.is_local) {
                if (pf.is_const) errDeleteConstProp(key);
                eraseMember(key);
            }
        }

        void clearProperties() {
            checkModify();
            ownForEach([&](const std::string& k, const PropertyDescriptor& p) {
                if (!p.is_local && p.is_const) errDeleteConstProp(k);
            });
            // 槽位整体清空（只留 private / local 那份，它们住在溢出表）
            if (slots) {
                const int total = static_cast<int>(classDef->slotNames.size());
                for (int i = 0; i < total; ++i) {
                    const std::string& k = classDef->slotNames[static_cast<size_t>(i)];
                    auto it = properties.find(k);
                    if (it == properties.end() || !it->second.is_local) clearSlot(i);
                }
            }
            for (auto it = properties.begin(); it != properties.end(); ) {
                if (!it->second.is_local) {
                    it = properties.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void setProperty(const std::string& key, const Value& val) {
            checkModify();
            const PropFlags existing = propFlags(key);
            if (ownHas(key)) {
                if (existing.is_local) JC2_THROW(RuntimeError, "Cannot modify private property '" + key + "'.");
                if (existing.is_const) errModifyConstProp(key);
                *ownGetMut(key) = val;
            } else {
                // ★ 类链上的 const 成员不许被实例影子覆盖（见 docs/OOP_MODEL_DESIGN.md §2.6）
                for (auto* cc = classDef; cc; cc = cc->parent) {
                    auto cit = cc->properties.find(key);
                    // 字段声明登记不算类成员：实例上的那份正是这个字段自己的值
                    if (cit != cc->properties.end() && !cit->second.is_local && !cit->second.is_field_decl && cit->second.is_const)
                        errModifyConstProp(key);
                }
                ownPut(key, val, false, false);
            }
        }

    private:
        void clearSlot(int i) {
            if (i < SLOT_INLINE) {
                slotsOwned &= ~(1ull << i);
            } else if (slotsOwnedBig) {
                slotsOwnedBig[i / 64] &= ~(1ull << (i % 64));
            }
        }
        void eraseMember(const std::string& key) {
            int idx; uint64_t* word; uint64_t bit;
            if (slotLookupMut(key, idx, word, bit)) {
                *word &= ~bit;
                return;
            }
            properties.erase(key);
        }
    };
    struct ObjSuper : public Obj {
        ObjInstance* instance = nullptr;
        ObjClass* parentClass = nullptr;
        ObjSuper() { type = ObjType::SUPER_PROXY; }
    };
    struct ObjSym : public Obj {
        SymExpr sym;
        ObjSym(SymExpr s) : sym(std::move(s)) { type = ObjType::SYMBOLIC; }
    };

    // ★ 解包标记（调用侧 `...expr` 展开用的内部标记，不暴露给用户）
    struct ObjSpread : public Obj {
        Value value;      // list（位置解包）或 dict（关键字解包）
        bool isKeyword = false; // true = 关键字解包
        ObjSpread() { type = ObjType::SPREAD; }
        void clear() override { value = Value::none(); }
    };

    // Native task payload lives in src/vm/VM.cpp; Value.h only carries the
    // GC-visible shell so ObjType dispatch stays in the memory layer.
    struct ObjTask : public Obj {
        void* state = nullptr;
        ObjTask() { type = ObjType::TASK; }
        void clear() override;
        std::string describe() const;
    };

    struct ObjSlice : public Obj {
        static constexpr int SLICE_NONE = INT32_MIN;
        int start;
        int end;
        int step;
        ObjSlice() : start(SLICE_NONE), end(SLICE_NONE), step(SLICE_NONE) { type = ObjType::SLICE; }

        SliceInfo compute(int dimSize) const {
            int s = (step == SLICE_NONE) ? 1 : step;
            if (s == 0) JC2_THROW(ValueError, "slice step cannot be zero.");

            int st, en;
            if (s > 0) {
                st = (start == SLICE_NONE) ? 0 : start;
                en = (end == SLICE_NONE) ? dimSize : end;
            } else {
                st = (start == SLICE_NONE) ? dimSize - 1 : start;
                en = (end == SLICE_NONE) ? -1 : end;
            }

            if (st < 0) st += dimSize;
            if (en < 0 && end != SLICE_NONE) en += dimSize;

            if (s > 0) {
                st = std::max(0, std::min(dimSize, st));
                en = std::max(0, std::min(dimSize, en));
            } else {
                st = std::max(-1, std::min(dimSize - 1, st));
                en = std::max(-1, std::min(dimSize - 1, en));
            }

            int count = 0;
            if (s > 0) {
                if (en > st) count = (en - st + s - 1) / s;
            } else {
                if (en < st) count = (st - en - s - 1) / (-s);
            }

            return { st, s, count };
        }

        Value getProperty(const std::string& name) const {
            if (name == "start") return start == SLICE_NONE ? Value::none() : Value(start);
            if (name == "end") return end == SLICE_NONE ? Value::none() : Value(end);
            if (name == "step") return step == SLICE_NONE ? Value::none() : Value(step);
            return Value::uninit();
        }
    };

    inline Value::Value(SymExpr val) : as_bits(QNAN | TAG_NONE) {
        // ★ 符号层的数值节点（SymNum）不再在这里被拆成原生 int / Fraction /
        //   double / BigInt。
        //   曾在此降级，于是每个 CAS 出口都"自动"掉类型：cas.diff(x,x) → int 1、
        //   cas.simplify(x-x) → int 0。而 regMath 判据是"参数是否 Symbolic"，
        //   掉成原生数值后再喂回去（exp(cas.diff(x,x))）就走数值分支、变成浮点，
        //   精确形式再也拿不回来。
        //   现在一律包装为 ObjSym，符号域内的精确性得以跨越 VM 边界。打印仍是 1
        //   （ObjSym 走符号打印），但类型是 symbolic。
        *this = fromObj(GcHeap::get().allocate<ObjSym>(std::move(val)));
    }

    inline SymExpr Value::asSymbolic() const {
        if (isSymbolic()) return static_cast<ObjSym*>(asObj())->sym;
        if (isInt32()) return SymExpr(BigInt(asInt32()));
        if (isBool()) return SymExpr(BigInt(asBool() ? 1 : 0));
        if (isFloat()) return SymExpr(asFloatRaw());
        if (isObjType(ObjType::BIGINT)) return SymExpr(static_cast<ObjBigInt*>(asObj())->num);
        if (isObjType(ObjType::FRACTION)) return SymExpr(static_cast<ObjFraction*>(asObj())->frac);
        if (isObjType(ObjType::COMPLEX)) return SymExpr(static_cast<ObjComplex*>(asObj())->comp);
        if (isObjType(ObjType::SYM_MATRIX)) JC2_THROW(TypeError, "Cannot convert a symbolic matrix to a scalar symbolic expression.");
        JC2_THROW(TypeError, "Expected a symbolic expression or exact number.");
    }

    inline ObjInstance* Value::asInstance() const {
        if (!isInstance()) JC2_THROW(TypeError, "Expected an instance.");
        return static_cast<ObjInstance*>(asObj());
    }

    inline ObjSuper* Value::asSuperProxy() const {
        if (!isSuperProxy()) JC2_THROW(TypeError, "Expected super proxy.");
        return static_cast<ObjSuper*>(asObj());
    }

    inline ObjSlice* Value::asSlice() const {
        if (!isSlice()) JC2_THROW(TypeError, "Expected a slice.");
        return static_cast<ObjSlice*>(asObj());
    }

    inline IndexRange Value::parseIndex(int dimSize, bool noThrow) const {
        if (isSlice()) {
            return { true, 0, asSlice()->compute(dimSize) };
        } else {
            int64_t val64 = 0;
            if (isInt32()) {
                val64 = asInt32();
            } else if (isFloat()) {
                val64 = static_cast<int64_t>(std::round(asFloatRaw()));
            } else if (isBigInt()) {
                try { val64 = asBigInt().toInt64(); } catch (...) { errIndexAbsTooLarge(); }
            } else {
                val64 = static_cast<int64_t>(std::round(asFloat()));
            }
            
            if (val64 > 2147483647LL || val64 < -2147483647LL) {
                errIndexAbsTooLarge();
            }
            
            int i = static_cast<int>(val64);
            if (i < 0) i += dimSize;
            if (i < 0 || i >= dimSize) {
                if (noThrow) return { false, -1, {0,0,0} };
                JC2_THROW(ValueError, "Index " + std::to_string(i) + " out of bounds (size " + std::to_string(dimSize) + ").");
            }
            return { false, i, {0,0,0} };
        }
    }

    inline Value Value::makeSuperProxy(ObjInstance* inst, ObjClass* parent) {
        ObjSuper* sp = GcHeap::get().allocate<ObjSuper>();
        sp->instance = inst;
        sp->parentClass = parent;
        return Value(sp);
    }

    // toString / toRepr 的实现在文件后部（与 operator<< 一起，依赖 printValue 核心函数）

    inline void ObjInstance::clearTotal() {
        nativeData.reset(); 
        if (c_nativeDtor && c_nativeData) {
            c_nativeDtor(c_nativeData);
        }
        c_nativeData = nullptr;
        c_nativeDtor = nullptr;
        c_nativeClone = nullptr;
        properties.clear();
        privateMembers.clear();
        delete[] slots;
        slots = nullptr;
        delete[] slotsOwnedBig;
        slotsOwnedBig = nullptr;
        slotsOwned = 0;
    }

    struct ObjUpVal : public Obj {
        Value* location = nullptr;
        Value closed;
        int stackIndex = -1;
        ObjUpVal* nextOpen = nullptr;
        bool isGlobalRef = false;
        uint32_t globalSlot = 0;
        ObjUpVal() { type = ObjType::UPVALUE; }
        void clearTotal() override { closed = Value::none(); location = nullptr; }
    };

    struct NamespaceField {
        ObjUpVal* upval = nullptr;
        bool isConst = false;
    };

    struct ObjNamespace : public Obj {
        std::string name;
        std::unordered_map<std::string, NamespaceField> fields;
        // Keys copied in by `include`; a direct namespace field cannot silently
        // overwrite one of these at BUILD_NAMESPACE.
        std::unordered_set<std::string> includedFields;
        bool is_frozen = false;
        // 包命名空间不允许在成员缺失时回落到全局内建函数。
        bool is_package = false;
        ObjNamespace() { type = ObjType::NAMESPACE; }
        void checkModify() const { if (is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen Namespace."); }
        void clear() override { clearFields(); includedFields.clear(); }
        void clearTotal() override { fields.clear(); includedFields.clear(); }

        void removeField(const std::string& key) {
            checkModify();
            auto it = fields.find(key);
            if (it == fields.end()) errKeyNotFound(key);
            if (it->second.isConst) errDeleteConstProp(key);
            fields.erase(it);
        }

        void discardField(const std::string& key) {
            checkModify();
            auto it = fields.find(key);
            if (it != fields.end()) {
                if (it->second.isConst) errDeleteConstProp(key);
                fields.erase(it);
            }
        }

        void clearFields() {
            checkModify();
            for (const auto& [k, field] : fields) {
                if (field.isConst) errDeleteConstProp(k);
            }
            fields.clear();
        }

        void setField(const std::string& key, const Value& val) {
            checkModify();
            auto it = fields.find(key);
            if (it != fields.end()) {
                if (it->second.isConst) errModifyConstProp(key);
                *(it->second.upval->location) = val;
            } else {
                auto uv = GcHeap::get().allocate<ObjUpVal>();
                uv->closed = val;
                uv->location = &uv->closed;
                fields[key] = { uv, false };
            }
        }
    };

    struct ObjList : public Obj {
        std::vector<Value> vec;
        bool is_frozen = false;
        mutable bool is_hashable_cached = false;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjList() { type = ObjType::LIST; }
        void checkModify() const { if (is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen List."); }
        std::vector<Value>& mut() { checkModify(); return vec; }
        void clear() override { checkModify(); clearTotal(); }
        void clearTotal() override { vec.clear(); }
    };
    struct ObjDict : public Obj {
        std::vector<std::pair<Value, Value>> elements;
        std::vector<uint8_t> alive;
        DictKeyIndex keyMap;
        bool is_frozen = false;
        mutable bool is_hashable_cached = false;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjDict() : keyMap(this) { type = ObjType::DICT; }
        void checkModify() const { if (is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen Dict."); }
        void clear() override { checkModify(); clearTotal(); }
        void clearTotal() override { elements.clear(); alive.clear(); keyMap.clear(); }
        size_t liveSize() const { return keyMap.size(); }
        bool isAlive(size_t i) const { return i < alive.size() && alive[i] != 0; }
        void set(const Value& key, const Value& val) {
            checkModify();
            auto it = keyMap.find(key);
            if (it != keyMap.end()) {
                elements[it->second].second = val;
            } else {
                size_t idx = elements.size();
                keyMap[key] = idx;
                elements.push_back({key, val});
                alive.push_back(1);
                keyMap.compactIfNeeded();
            }
        }
        void remove(const Value& key) {
            checkModify();
            auto it = keyMap.find(key);
            if (it == keyMap.end()) errKeyNotFound(key.toRepr());
            keyMap.erase(it);
        }
        void discard(const Value& key) {
            checkModify();
            auto it = keyMap.find(key);
            if (it != keyMap.end()) keyMap.erase(it);
        }
    };

    inline DictKeyIndex::Iterator DictKeyIndex::find(const Value& key) const {
        // The lookup key must survive a callback that removes its entry.
        Value lookupKey = key;
        GcValueGuard lookupGuard(lookupKey);
        uint64_t hash = static_cast<uint64_t>(ValueHasher{}(lookupKey));

        for (;;) {
            if (buckets_.empty()) return Iterator{};
            uint64_t version = version_;
            const size_t mask = buckets_.size() - 1;
            size_t pos = static_cast<size_t>(hash) & mask;

            for (size_t probes = 0; probes < buckets_.size(); ++probes) {
                if (version_ != version) break;
                Bucket bucket = buckets_[pos];

                if (bucket.state == BucketState::Empty) return Iterator{};
                if (bucket.state == BucketState::Used && bucket.hash == hash) {
                    Value candidate = owner_->elements[static_cast<size_t>(bucket.element)].first;
                    GcValueGuard candidateGuard(candidate);
                    bool equal = ValueEqual{}(lookupKey, candidate);
                    if (version_ != version) break;
                    if (equal) return Iterator{static_cast<size_t>(bucket.element), false, pos};
                }
                pos = (pos + 1) & mask;
            }
            if (version_ == version) return Iterator{};
            // A callback changed the table; restart from the current version.
        }
    }

    inline DictKeyIndex::Iterator DictKeyIndex::findHashed(uint64_t hash) const {
        if (buckets_.empty()) return Iterator{};
        const size_t mask = buckets_.size() - 1;
        size_t pos = static_cast<size_t>(hash) & mask;
        for (size_t probes = 0; probes < buckets_.size(); ++probes) {
            const Bucket& bucket = buckets_[pos];
            if (bucket.state == BucketState::Empty) return Iterator{};
            if (bucket.state == BucketState::Used && bucket.hash == hash) {
                return Iterator{static_cast<size_t>(bucket.element), false, pos};
            }
            pos = (pos + 1) & mask;
        }
        return Iterator{};
    }

    inline DictKeyIndex::Iterator DictKeyIndex::nextHashed(Iterator it, uint64_t hash) const {
        if (buckets_.empty() || it.atEnd) return Iterator{};
        const size_t mask = buckets_.size() - 1;
        size_t pos = (it.slot + 1) & mask;
        for (size_t probes = 0; probes < buckets_.size(); ++probes) {
            const Bucket& bucket = buckets_[pos];
            if (bucket.state == BucketState::Empty) return Iterator{};
            if (bucket.state == BucketState::Used && bucket.hash == hash) {
                return Iterator{static_cast<size_t>(bucket.element), false, pos};
            }
            pos = (pos + 1) & mask;
        }
        return Iterator{};
    }

    inline void DictKeyIndex::insertHashed(const Value& key, size_t element, uint64_t hash) {
        (void)key;
        ensureCapacity(1);
        if (hashes_.size() <= element) hashes_.resize(element + 1, 0);
        if (owner_->alive.size() <= element) owner_->alive.resize(element + 1, 0);
        owner_->alive[element] = 1;
        hashes_[element] = hash;
        insertHash(hash, element);
        live_++;
        version_++;
    }

    inline void DictKeyIndex::setIndex(const Value& key, size_t element) {
        Value lookupKey = key;
        GcValueGuard lookupGuard(lookupKey);
        Iterator found = find(lookupKey);
        if (!found.atEnd) {
            // The key is already indexed at its current element slot.
            return;
        }

        uint64_t hash = static_cast<uint64_t>(ValueHasher{}(lookupKey));
        ensureCapacity(1);
        if (hashes_.size() <= element) hashes_.resize(element + 1, 0);
        if (owner_->alive.size() <= element) owner_->alive.resize(element + 1, 0);
        owner_->alive[element] = 1;
        hashes_[element] = hash;
        insertHash(hash, element);
        live_++;
        version_++;
    }

    inline void DictKeyIndex::insertHash(uint64_t hash, size_t element) {
        const size_t mask = buckets_.size() - 1;
        size_t pos = static_cast<size_t>(hash) & mask;
        size_t tomb = static_cast<size_t>(-1);
        for (;;) {
            Bucket& bucket = buckets_[pos];
            if (bucket.state == BucketState::Empty) {
                size_t target = tomb == static_cast<size_t>(-1) ? pos : tomb;
                buckets_[target] = {hash, static_cast<int32_t>(element), BucketState::Used};
                if (tomb != static_cast<size_t>(-1)) tombstones_--;
                return;
            }
            if (bucket.state == BucketState::Tomb && tomb == static_cast<size_t>(-1)) tomb = pos;
            pos = (pos + 1) & mask;
        }
    }

    inline void DictKeyIndex::rehash(size_t capacity, bool compact) {
        size_t cap = 8;
        while (cap < capacity) cap <<= 1;

        if (!compact) {
            std::vector<Bucket> next(cap);
            for (size_t i = 0; i < owner_->elements.size(); ++i) {
                if (!owner_->isAlive(i)) continue;
                uint64_t hash = i < hashes_.size() ? hashes_[i] : 0;
                size_t pos = static_cast<size_t>(hash) & (cap - 1);
                while (next[pos].state == BucketState::Used) pos = (pos + 1) & (cap - 1);
                next[pos] = {hash, static_cast<int32_t>(i), BucketState::Used};
            }
            buckets_.swap(next);
            tombstones_ = 0;
            version_++;
            return;
        }

        std::vector<std::pair<Value, Value>> compacted;
        std::vector<uint8_t> compactedAlive;
        std::vector<uint64_t> compactedHashes;
        for (size_t i = 0; i < owner_->elements.size(); ++i) {
            if (!owner_->isAlive(i)) continue;
            compacted.push_back(owner_->elements[i]);
            compactedAlive.push_back(1);
            compactedHashes.push_back(i < hashes_.size() ? hashes_[i] : 0);
        }

        std::vector<Bucket> next(cap);
        for (size_t i = 0; i < compactedHashes.size(); ++i) {
            size_t pos = static_cast<size_t>(compactedHashes[i]) & (cap - 1);
            while (next[pos].state == BucketState::Used) pos = (pos + 1) & (cap - 1);
            next[pos] = {compactedHashes[i], static_cast<int32_t>(i), BucketState::Used};
        }
        owner_->elements.swap(compacted);
        owner_->alive.swap(compactedAlive);
        hashes_.swap(compactedHashes);
        buckets_.swap(next);
        tombstones_ = 0;
        version_++;
    }

    inline void DictKeyIndex::compactIfNeeded() {
        const size_t total = owner_->elements.size();
        if (total <= live_ + 8) return;
        if (total > live_ * 3 / 2) rehash(live_ * 2 + 8, true);
    }

    inline void DictKeyIndex::ensureCapacity(size_t extra) {
        if (buckets_.empty()) {
            rehash(8, false);
            return;
        }
        const size_t need = static_cast<size_t>(live_) + tombstones_ + extra;
        if (need * 4 >= buckets_.size() * 3) rehash(need * 2 + 8, false);
    }

    inline void DictKeyIndex::erase(const Iterator& it) {
        if (it.atEnd) return;
        const size_t element = it.second;
        bool removed = false;
        if (it.slot < buckets_.size()) {
            Bucket& bucket = buckets_[it.slot];
            if (bucket.state == BucketState::Used && bucket.element == static_cast<int32_t>(element)) {
                bucket.state = BucketState::Tomb;
                bucket.element = -1;
                bucket.hash = 0;
                live_--;
                tombstones_++;
                removed = true;
            }
        }
        if (!removed) {
            for (auto& bucket : buckets_) {
                if (bucket.state == BucketState::Used && bucket.element == static_cast<int32_t>(element)) {
                    bucket.state = BucketState::Tomb;
                    bucket.element = -1;
                    bucket.hash = 0;
                    live_--;
                    tombstones_++;
                    break;
                }
            }
        }
        if (element < owner_->alive.size()) owner_->alive[element] = 0;
        if (element < owner_->elements.size()) {
            owner_->elements[element].first = Value::none();
            owner_->elements[element].second = Value::none();
        }
        version_++;
    }

    inline void DictKeyIndex::clear() {
        buckets_.clear();
        hashes_.clear();
        live_ = 0;
        tombstones_ = 0;
        version_++;
    }

    inline void DictKeyIndex::reserve(size_t count) {
        if (count == 0) return;
        if (count * 4 >= buckets_.size() * 3) rehash(count * 2 + 8, true);
    }

    inline DictKeyIndex::Ref& DictKeyIndex::Ref::operator=(size_t element) {
        index->setIndex(*key, element);
        return *this;
    }

    class SetKeyIndex {
    public:
        enum class BucketState : uint8_t { Empty = 0, Used = 1, Tomb = 2 };
        struct Bucket {
            uint64_t hash = 0;
            int32_t element = -1;
            BucketState state = BucketState::Empty;
        };
        struct Iterator {
            size_t second = 0;
            bool atEnd = true;
            size_t slot = 0;
            Iterator* operator->() { return this; }
            const Iterator* operator->() const { return this; }
            bool operator==(const Iterator& other) const {
                return atEnd == other.atEnd && (atEnd || second == other.second);
            }
            bool operator!=(const Iterator& other) const { return !(*this == other); }
        };

        explicit SetKeyIndex(ObjSet* owner) : owner_(owner) {}
        Iterator find(const Value& value) const;
        Iterator findHashed(uint64_t hash) const;
        Iterator nextHashed(Iterator it, uint64_t hash) const;
        void insertHashed(const Value& value, size_t element, uint64_t hash);
        Iterator end() const { return Iterator{}; }
        void insert(const Value& value);
        void erase(const Iterator& it);
        void erase(const Value& value);
        void clear();
        void reserve(size_t count);
        size_t size() const { return live_; }
        void compactIfNeeded();

    private:
        ObjSet* owner_;
        std::vector<Bucket> buckets_;
        std::vector<uint64_t> hashes_;
        uint64_t version_ = 0;
        uint32_t live_ = 0;
        uint32_t tombstones_ = 0;

        void insertHash(uint64_t hash, size_t element);
        void rehash(size_t capacity, bool compact);
        void ensureCapacity(size_t extra);
    };

    struct ObjSet : public Obj {
        std::vector<Value> elements;
        std::vector<uint8_t> alive;
        SetKeyIndex keys;
        bool is_frozen = false;
        mutable bool is_hashable_cached = false;
        mutable bool has_cached_hash = false;
        mutable size_t cached_hash = 0;
        ObjSet() : keys(this) { type = ObjType::SET; }
        void checkModify() const { if (is_frozen) JC2_THROW(RuntimeError, "Cannot modify frozen Set."); }
        void clear() override { checkModify(); clearTotal(); }
        void clearTotal() override { elements.clear(); alive.clear(); keys.clear(); }
        size_t liveSize() const { return keys.size(); }
        bool isAlive(size_t i) const { return i < alive.size() && alive[i] != 0; }
        void add(const Value& val) {
            checkModify();
            if (keys.find(val) == keys.end()) {
                keys.insert(val);
                elements.push_back(val);
                alive.push_back(1);
                keys.compactIfNeeded();
            }
        }
        void remove(const Value& val) {
            checkModify();
            auto it = keys.find(val);
            if (it == keys.end()) JC2_THROW(RuntimeError, "Element " + val.toRepr() + " not found in Set.");
            keys.erase(it);
        }
        void discard(const Value& val) {
            checkModify();
            auto it = keys.find(val);
            if (it != keys.end()) keys.erase(it);
        }
        Value pop() {
            checkModify();
            for (size_t i = elements.size(); i > 0; --i) {
                size_t idx = i - 1;
                if (!isAlive(idx)) continue;
                Value result = elements[idx];
                auto it = keys.find(result);
                if (it != keys.end()) keys.erase(it);
                return result;
            }
            JC2_THROW(RuntimeError, "setPop() on empty Set.");
        }
    };

    inline SetKeyIndex::Iterator SetKeyIndex::find(const Value& value) const {
        Value lookupValue = value;
        GcValueGuard lookupGuard(lookupValue);
        uint64_t hash = static_cast<uint64_t>(ValueHasher{}(lookupValue));

        for (;;) {
            if (buckets_.empty()) return Iterator{};
            uint64_t version = version_;
            const size_t mask = buckets_.size() - 1;
            size_t pos = static_cast<size_t>(hash) & mask;

            for (size_t probes = 0; probes < buckets_.size(); ++probes) {
                if (version_ != version) break;
                Bucket bucket = buckets_[pos];
                if (bucket.state == BucketState::Empty) return Iterator{};
                if (bucket.state == BucketState::Used && bucket.hash == hash) {
                    Value candidate = owner_->elements[static_cast<size_t>(bucket.element)];
                    GcValueGuard candidateGuard(candidate);
                    bool equal = ValueEqual{}(lookupValue, candidate);
                    if (version_ != version) break;
                    if (equal) return Iterator{static_cast<size_t>(bucket.element), false, pos};
                }
                pos = (pos + 1) & mask;
            }
            if (version_ == version) return Iterator{};
        }
    }

    inline SetKeyIndex::Iterator SetKeyIndex::findHashed(uint64_t hash) const {
        if (buckets_.empty()) return Iterator{};
        const size_t mask = buckets_.size() - 1;
        size_t pos = static_cast<size_t>(hash) & mask;
        for (size_t probes = 0; probes < buckets_.size(); ++probes) {
            const Bucket& bucket = buckets_[pos];
            if (bucket.state == BucketState::Empty) return Iterator{};
            if (bucket.state == BucketState::Used && bucket.hash == hash) {
                return Iterator{static_cast<size_t>(bucket.element), false, pos};
            }
            pos = (pos + 1) & mask;
        }
        return Iterator{};
    }

    inline SetKeyIndex::Iterator SetKeyIndex::nextHashed(Iterator it, uint64_t hash) const {
        if (buckets_.empty() || it.atEnd) return Iterator{};
        const size_t mask = buckets_.size() - 1;
        size_t pos = (it.slot + 1) & mask;
        for (size_t probes = 0; probes < buckets_.size(); ++probes) {
            const Bucket& bucket = buckets_[pos];
            if (bucket.state == BucketState::Empty) return Iterator{};
            if (bucket.state == BucketState::Used && bucket.hash == hash) {
                return Iterator{static_cast<size_t>(bucket.element), false, pos};
            }
            pos = (pos + 1) & mask;
        }
        return Iterator{};
    }

    inline void SetKeyIndex::insertHashed(const Value& value, size_t element, uint64_t hash) {
        (void)value;
        ensureCapacity(1);
        if (hashes_.size() <= element) hashes_.resize(element + 1, 0);
        if (owner_->alive.size() <= element) owner_->alive.resize(element + 1, 0);
        owner_->alive[element] = 1;
        hashes_[element] = hash;
        insertHash(hash, element);
        live_++;
        version_++;
    }

    inline void SetKeyIndex::insert(const Value& value) {        Value lookupValue = value;
        GcValueGuard lookupGuard(lookupValue);
        if (!find(lookupValue).atEnd) return;
        uint64_t hash = static_cast<uint64_t>(ValueHasher{}(lookupValue));
        ensureCapacity(1);
        size_t element = owner_->elements.size();
        if (hashes_.size() <= element) hashes_.resize(element + 1, 0);
        if (owner_->alive.size() <= element) owner_->alive.resize(element + 1, 0);
        owner_->alive[element] = 1;
        hashes_[element] = hash;
        insertHash(hash, element);
        live_++;
        version_++;
    }

    inline void SetKeyIndex::insertHash(uint64_t hash, size_t element) {
        const size_t mask = buckets_.size() - 1;
        size_t pos = static_cast<size_t>(hash) & mask;
        size_t tomb = static_cast<size_t>(-1);
        for (;;) {
            Bucket& bucket = buckets_[pos];
            if (bucket.state == BucketState::Empty) {
                size_t target = tomb == static_cast<size_t>(-1) ? pos : tomb;
                buckets_[target] = {hash, static_cast<int32_t>(element), BucketState::Used};
                if (tomb != static_cast<size_t>(-1)) tombstones_--;
                return;
            }
            if (bucket.state == BucketState::Tomb && tomb == static_cast<size_t>(-1)) tomb = pos;
            pos = (pos + 1) & mask;
        }
    }

    inline void SetKeyIndex::rehash(size_t capacity, bool compact) {
        size_t cap = 8;
        while (cap < capacity) cap <<= 1;

        if (!compact) {
            std::vector<Bucket> next(cap);
            for (size_t i = 0; i < owner_->elements.size(); ++i) {
                if (!owner_->isAlive(i)) continue;
                uint64_t hash = i < hashes_.size() ? hashes_[i] : 0;
                size_t pos = static_cast<size_t>(hash) & (cap - 1);
                while (next[pos].state == BucketState::Used) pos = (pos + 1) & (cap - 1);
                next[pos] = {hash, static_cast<int32_t>(i), BucketState::Used};
            }
            buckets_.swap(next);
            tombstones_ = 0;
            version_++;
            return;
        }

        std::vector<Value> compacted;
        std::vector<uint8_t> compactedAlive;
        std::vector<uint64_t> compactedHashes;
        for (size_t i = 0; i < owner_->elements.size(); ++i) {
            if (!owner_->isAlive(i)) continue;
            compacted.push_back(owner_->elements[i]);
            compactedAlive.push_back(1);
            compactedHashes.push_back(i < hashes_.size() ? hashes_[i] : 0);
        }

        std::vector<Bucket> next(cap);
        for (size_t i = 0; i < compactedHashes.size(); ++i) {
            size_t pos = static_cast<size_t>(compactedHashes[i]) & (cap - 1);
            while (next[pos].state == BucketState::Used) pos = (pos + 1) & (cap - 1);
            next[pos] = {compactedHashes[i], static_cast<int32_t>(i), BucketState::Used};
        }
        owner_->elements.swap(compacted);
        owner_->alive.swap(compactedAlive);
        hashes_.swap(compactedHashes);
        buckets_.swap(next);
        tombstones_ = 0;
        version_++;
    }

    inline void SetKeyIndex::compactIfNeeded() {
        const size_t total = owner_->elements.size();
        if (total <= live_ + 8) return;
        if (total > live_ * 3 / 2) rehash(live_ * 2 + 8, true);
    }

    inline void SetKeyIndex::ensureCapacity(size_t extra) {
        if (buckets_.empty()) {
            rehash(8, false);
            return;
        }
        const size_t need = static_cast<size_t>(live_) + tombstones_ + extra;
        if (need * 4 >= buckets_.size() * 3) rehash(need * 2 + 8, false);
    }

    inline void SetKeyIndex::erase(const Iterator& it) {
        if (it.atEnd) return;
        const size_t element = it.second;
        bool removed = false;
        if (it.slot < buckets_.size()) {
            Bucket& bucket = buckets_[it.slot];
            if (bucket.state == BucketState::Used && bucket.element == static_cast<int32_t>(element)) {
                bucket.state = BucketState::Tomb;
                bucket.element = -1;
                bucket.hash = 0;
                live_--;
                tombstones_++;
                removed = true;
            }
        }
        if (!removed) {
            for (auto& bucket : buckets_) {
                if (bucket.state == BucketState::Used && bucket.element == static_cast<int32_t>(element)) {
                    bucket.state = BucketState::Tomb;
                    bucket.element = -1;
                    bucket.hash = 0;
                    live_--;
                    tombstones_++;
                    break;
                }
            }
        }
        if (element < owner_->alive.size()) owner_->alive[element] = 0;
        if (element < owner_->elements.size()) owner_->elements[element] = Value::none();
        version_++;
    }

    inline void SetKeyIndex::erase(const Value& value) {
        auto it = find(value);
        if (!it.atEnd) erase(it);
    }

    inline void SetKeyIndex::clear() {
        buckets_.clear();
        hashes_.clear();
        live_ = 0;
        tombstones_ = 0;
        version_++;
    }

    inline void SetKeyIndex::reserve(size_t count) {
        if (count == 0) return;
        if (count * 4 >= buckets_.size() * 3) rehash(count * 2 + 8, true);
    }



    inline Value operator*(const Value& lhs, const Value& rhs) {
        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            int64_t prod = static_cast<int64_t>(a) * b;
            if (prod >= -2147483648LL && prod <= 2147483647LL) return Value::fromInt32(static_cast<int32_t>(prod));
            return Value(BigInt(prod));
        }
        if (lhs.isNumber() && rhs.isNumber()) return Value(lhs.asNumber() * rhs.asNumber());
        
        if (lhs.isObjType(ObjType::SYM_MATRIX) || rhs.isObjType(ObjType::SYM_MATRIX)) {
            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX) || lhs.isObjType(ObjType::SYM_MATRIX);
            bool rhsIsMat = rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX) || rhs.isObjType(ObjType::SYM_MATRIX);
            if (lhsIsMat && rhsIsMat) return Value(lhs.asSymMatrix() * rhs.asSymMatrix());
            
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex() || lhs.isSymbolic();
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex() || rhs.isSymbolic();
            
            if (lhsIsMat && rhsIsScalar) return Value(lhs.asSymMatrix() * rhs.asSymbolic());
            if (lhsIsScalar && rhsIsMat) return Value(lhs.asSymbolic() * rhs.asSymMatrix());
        }

        if (lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(lhs.asObj())->mat * static_cast<ObjRealMatrix*>(rhs.asObj())->mat);
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(lhs.asObj())->mat * static_cast<ObjComplexMatrix*>(rhs.asObj())->mat);
            if (lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(lhs.asComplexMatrix() * rhs.asComplexMatrix());
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX)) return Value(lhs.asComplexMatrix() * rhs.asComplexMatrix());
            
            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool rhsIsMat = rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex();
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex();

            if (lhsIsMat && rhsIsScalar) {
                if (lhs.isObjType(ObjType::REAL_MATRIX) && !rhs.isComplex()) return Value(static_cast<ObjRealMatrix*>(lhs.asObj())->mat * rhs.asFloat());
                return Value(lhs.asComplexMatrix() * rhs.asComplex());
            }
            if (lhsIsScalar && rhsIsMat) {
                if (rhs.isObjType(ObjType::REAL_MATRIX) && !rhs.isComplex()) return Value(static_cast<ObjRealMatrix*>(rhs.asObj())->mat * lhs.asFloat());
                return Value(rhs.asComplexMatrix() * rhs.asComplex());
            }
            
            if (lhs.isObjType(ObjType::STRING) && (rhs.isNumber() || rhs.isObjType(ObjType::BIGINT))) {
                int n = static_cast<int>(rhs.asFloat());
                if (n < 0) errStrRepeatNeg();
                std::string result;
                const std::string& s = static_cast<ObjString*>(lhs.asObj())->str;
                result.reserve(s.size() * n);
                for (int i = 0; i < n; ++i) result += s;
                return Value(result);
            }
            if ((lhs.isNumber() || lhs.isObjType(ObjType::BIGINT)) && rhs.isObjType(ObjType::STRING)) {
                int n = static_cast<int>(lhs.asFloat());
                if (n < 0) errStrRepeatNeg();
                std::string result;
                const std::string& s = static_cast<ObjString*>(rhs.asObj())->str;
                result.reserve(s.size() * n);
                for (int i = 0; i < n; ++i) result += s;
                return Value(result);
            }

            if (lhs.isObjType(ObjType::SET) && rhs.isObjType(ObjType::SET)) {
                ObjSet* s1 = static_cast<ObjSet*>(lhs.asObj());
                ObjSet* s2 = static_cast<ObjSet*>(rhs.asObj());
                ObjSet* res = GcHeap::get().allocate<ObjSet>();
                GcObjGuard guard(res);
                for (size_t _i = 0; _i < s1->elements.size(); ++_i) { if (!s1->isAlive(_i)) continue; const auto& v1 = s1->elements[_i];
                    for (size_t _j = 0; _j < s2->elements.size(); ++_j) { if (!s2->isAlive(_j)) continue; const auto& v2 = s2->elements[_j];
                        ObjList* pair = GcHeap::get().allocate<ObjList>();
                        pair->vec.push_back(v1);
                        pair->vec.push_back(v2);
                        pair->is_frozen = true;
                        pair->is_hashable_cached = true;
                        Value pairVal(pair);
                        res->add(pairVal);
                    }
                }
                return Value(res);
            }

            if (lhs.isSymbolic() || rhs.isSymbolic()) return Value(lhs.asSymbolic() * rhs.asSymbolic());


            if (lhs.isObjType(ObjType::COMPLEX) || rhs.isObjType(ObjType::COMPLEX)) return Value(lhs.asComplex() * rhs.asComplex());
            
            bool lhsIsExactInt = lhs.isBigInt() || lhs.isInt32();
            bool rhsIsExactInt = rhs.isBigInt() || rhs.isInt32();
            if (lhsIsExactInt && rhsIsExactInt) return Value(lhs.asBigInt() * rhs.asBigInt());
            if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac * static_cast<ObjFraction*>(rhs.asObj())->frac);
            if (lhs.isObjType(ObjType::FRACTION) && rhsIsExactInt) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac * Fraction(rhs.asBigInt()));
            if (lhsIsExactInt && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(Fraction(lhs.asBigInt()) * static_cast<ObjFraction*>(rhs.asObj())->frac);
            
            if (lhs.isFloat() || rhs.isFloat()) return Value(lhs.asFloat() * rhs.asFloat());
        
        JC2_THROW(TypeError, "Cannot multiply '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value operator/(const Value& lhs, const Value& rhs) {
        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            if (b == 0) errDivByZero();
            if (a % b == 0) {
                if (a == -2147483648 && b == -1) return Value(BigInt(2147483648LL));
                return Value::fromInt32(a / b);
            }
            return Value(Fraction(BigInt(a), BigInt(b)));
        }
        if (lhs.isNumber() && rhs.isNumber()) {
            double b = rhs.asNumber();
            if (b == 0.0) errDivByZero();
            return Value(lhs.asNumber() / b);
        }
        
        if (rhs.isObjType(ObjType::SYM_MATRIX)) {
                return lhs * Value(rhs.asSymMatrix().inverse());
            }
            if (lhs.isObjType(ObjType::SYM_MATRIX)) {
                bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex() || rhs.isSymbolic();
                if (rhsIsScalar) return Value(lhs.asSymMatrix() / rhs.asSymbolic());
            }

        if (rhs.isObjType(ObjType::REAL_MATRIX)) {
                return lhs * Value(rhs.asRealMatrix().inverse());
            }
            if (rhs.isObjType(ObjType::COMPLEX_MATRIX)) {
                return lhs * Value(rhs.asComplexMatrix().inverse());
            }

            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex();

            if (lhsIsMat && rhsIsScalar) {
                if (rhs.isComplex()) {
                    Complex c = rhs.asComplex();
                    if (c == 0.0) JC2_THROW(MathError, "Division by zero complex number.");
                    return Value(lhs.asComplexMatrix() / c);
                } else {
                    double d = rhs.asFloat();
                    if (d == 0.0) errDivByZero();
                    if (lhs.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(lhs.asObj())->mat / d);
                    return Value(lhs.asComplexMatrix() / Complex(d, 0.0));
                }
            }

            if (lhs.isSymbolic() || rhs.isSymbolic()) return Value(lhs.asSymbolic() / rhs.asSymbolic());


            bool lhsIsExactInt = lhs.isBigInt() || lhs.isInt32();
            bool rhsIsExactInt = rhs.isBigInt() || rhs.isInt32();
            if (lhsIsExactInt && rhsIsExactInt) {
                BigInt a = lhs.asBigInt();
                BigInt b = rhs.asBigInt();
                if (b.isZero()) errDivByZero();
                if ((a % b).isZero()) return Value(a / b);
                return Value(Fraction(a, b));
            }
            if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac / static_cast<ObjFraction*>(rhs.asObj())->frac);
            if (lhs.isObjType(ObjType::FRACTION) && rhsIsExactInt) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac / Fraction(rhs.asBigInt()));
            if (lhsIsExactInt && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(Fraction(lhs.asBigInt()) / static_cast<ObjFraction*>(rhs.asObj())->frac);

            if (lhs.isObjType(ObjType::COMPLEX) || rhs.isObjType(ObjType::COMPLEX)) {
                Complex b = rhs.asComplex();
                if (b == 0.0) errDivByZero();
                return Value(lhs.asComplex() / b);
            }
            if (lhs.isFloat() || rhs.isFloat()) {
                double b = rhs.asFloat();
                if (b == 0.0) errDivByZero();
                return Value(lhs.asFloat() / b);
            }
        
        JC2_THROW(TypeError, "Cannot divide '" + lhs.typeName() + "' by '" + rhs.typeName() + "'.");
    }

    inline Value operator^(const Value& lhs, const Value& rhs) {
        if (lhs.isSymbolic() || rhs.isSymbolic()) return Value(lhs.asSymbolic() ^ rhs.asSymbolic());
        
        if (lhs.isObjType(ObjType::COMPLEX) || rhs.isObjType(ObjType::COMPLEX)) return Value(lhs.asComplex() ^ rhs.asComplex());

            if (lhs.isObjType(ObjType::SYM_MATRIX)) {
                bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex() || rhs.isSymbolic();
                if (rhsIsScalar) {
                    int n = 0;
                    if (rhs.isInt32()) n = rhs.asInt32();
                    else if (rhs.isFloat() && std::floor(rhs.asFloat()) == rhs.asFloat()) n = static_cast<int>(rhs.asFloat());
                    else if (rhs.isBigInt()) n = static_cast<int>(rhs.asBigInt().toInt64());
                    else JC2_THROW(SymbolicError, "Matrix power requires an integer exponent.");
                    return Value(lhs.asSymMatrix().power(n));
                }
            }

            if (lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX)) {
                bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex();
                if (rhsIsScalar) {
                    if (rhs.isComplex()) {
                        return Value((matLog(lhs.asComplexMatrix()) * rhs.asComplex()).matExp());
                    } else {
                        double b = rhs.asFloat();
                        if (Tol::isEq(b, std::round(b), 1e5)) return Value(lhs.asComplexMatrix().power(static_cast<int>(std::round(b))));
                        return Value((matLog(lhs.asComplexMatrix()) * Complex(b)).matExp());
                    }
                }
                if (rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(matPow(lhs.asComplexMatrix(), rhs.asComplexMatrix()));
            }
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex();
            if (lhsIsScalar && (rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX))) {
                return Value((rhs.asComplexMatrix() * log(lhs.asComplex())).matExp());
            }


            bool rhsIsExactInt = false;
            BigInt rhsInt(0);
            if (rhs.isObjType(ObjType::BIGINT)) {
                rhsIsExactInt = true;
                rhsInt = static_cast<ObjBigInt*>(rhs.asObj())->num;
            } else if (rhs.isInt32()) {
                rhsIsExactInt = true;
                rhsInt = BigInt(rhs.asInt32());
            } else if (rhs.isBool()) {
                rhsIsExactInt = true;
                rhsInt = BigInt(rhs.asBool() ? 1 : 0);
            } else if (rhs.isFloat()) {
                double d = rhs.asFloatRaw();
                if (std::isfinite(d) && d == std::floor(d) && std::abs(d) < 9e18) {
                    rhsIsExactInt = true;
                    rhsInt = BigInt(static_cast<int64_t>(d));
                }
            } else if (rhs.isObjType(ObjType::FRACTION)) {
                const auto& f = static_cast<ObjFraction*>(rhs.asObj())->frac;
                if (f.getDen() == BigInt(1)) {
                    rhsIsExactInt = true;
                    rhsInt = f.getNum();
                }
            }

            if (rhsIsExactInt) {
                if (lhs.isObjType(ObjType::BIGINT)) {
                    const BigInt& a = static_cast<ObjBigInt*>(lhs.asObj())->num;
                    if (rhsInt.isNegative()) return Value::fromFraction(Fraction(BigInt(1), a).pow(rhsInt.abs().toInt64()));
                    return Value(a.pow(rhsInt));
                }
                if (lhs.isObjType(ObjType::FRACTION)) {
                    const Fraction& a = static_cast<ObjFraction*>(lhs.asObj())->frac;
                    if (rhsInt.isNegative()) return Value::fromFraction(Fraction(a.getDen(), a.getNum()).pow(rhsInt.abs().toInt64()));
                    return Value::fromFraction(a.pow(rhsInt.toInt64()));
                }
                if (lhs.isInt32()) {
                    BigInt a(lhs.asInt32());
                    if (rhsInt.isNegative()) return Value::fromFraction(Fraction(BigInt(1), a).pow(rhsInt.abs().toInt64()));
                    return Value(a.pow(rhsInt));
                }
            }

            if (lhs.isObjType(ObjType::BIGINT) || lhs.isObjType(ObjType::FRACTION) || lhs.isInt32() || lhs.isBool()) {
                if (rhs.isObjType(ObjType::FRACTION)) {
                    Fraction b = static_cast<ObjFraction*>(rhs.asObj())->frac;
                    BigInt aNum = lhs.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(lhs.asObj())->frac.getNum() : lhs.asBigInt();
                    BigInt aDen = lhs.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(lhs.asObj())->frac.getDen() : BigInt(1);
                    
                    int64_t p = b.getNum().toInt64(), q = b.getDen().toInt64();
                    if (q < 0) { p = -p; q = -q; }
                    
                    auto [ok, val] = Value::tryExactRationalPow(aNum, aDen, p, q);
                    if (ok) return val;
                    
                    if (q > 0) {
                        int64_t k = p / q, r = p % q;
                        if (r < 0) { r += q; k -= 1; }
                        if (k != 0 && r != 0) {
                            Value exactPart = lhs ^ Value(BigInt(k));
                            GcValueGuard guard(exactPart);
                            Value symPart = Value(SymExpr(Fraction(aNum, aDen)) ^ SymExpr(Fraction(BigInt(r), BigInt(q))));
                            return exactPart * symPart;
                        }
                    }
                    return Value(SymExpr(Fraction(aNum, aDen)) ^ SymExpr(b));
                }
            }

            double a = lhs.asFloat(), b = rhs.asFloat();
            if (a < 0 && std::floor(b) != b) {
                return Value(Complex(a, 0.0) ^ Complex(b, 0.0));
            }
            double res = std::pow(a, b);
            return Value(res);

        JC2_THROW(TypeError, "Power operation not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline bool operator<(const Value& a, const Value& b) {
        if ((a.isBigInt() || a.isInt32() || a.isBool()) && (b.isBigInt() || b.isInt32() || b.isBool())) return a.asBigInt() < b.asBigInt();
        if (a.isObjType(ObjType::FRACTION) && b.isObjType(ObjType::FRACTION)) return static_cast<ObjFraction*>(a.asObj())->frac < static_cast<ObjFraction*>(b.asObj())->frac;
        if ((a.isObjType(ObjType::FRACTION) && (b.isNumber() || b.isBigInt())) || (b.isObjType(ObjType::FRACTION) && (a.isNumber() || a.isBigInt()))) {
            try {
                auto getF = [](const Value& v) { return v.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(v.asObj())->frac : (v.isFloat() ? Fraction::fromFloat(v.asFloatRaw()) : Fraction(v.asBigInt())); };
                return getF(a) < getF(b);
            } catch (...) { return a.asFloat() < b.asFloat(); }
        }
        if (a.isString() && b.isString()) return a.asString() < b.asString();
        return a.asFloat() < b.asFloat();
    }

    inline bool operator<=(const Value& a, const Value& b) {
        if ((a.isBigInt() || a.isInt32() || a.isBool()) && (b.isBigInt() || b.isInt32() || b.isBool())) return a.asBigInt() <= b.asBigInt();
        if (a.isObjType(ObjType::FRACTION) && b.isObjType(ObjType::FRACTION)) return static_cast<ObjFraction*>(a.asObj())->frac <= static_cast<ObjFraction*>(b.asObj())->frac;
        if ((a.isObjType(ObjType::FRACTION) && (b.isNumber() || b.isBigInt())) || (b.isObjType(ObjType::FRACTION) && (a.isNumber() || a.isBigInt()))) {
            try {
                auto getF = [](const Value& v) { return v.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(v.asObj())->frac : (v.isFloat() ? Fraction::fromFloat(v.asFloatRaw()) : Fraction(v.asBigInt())); };
                return getF(a) <= getF(b);
            } catch (...) { return a.asFloat() <= b.asFloat(); }
        }
        if (a.isString() && b.isString()) return a.asString() <= b.asString();
        return a.asFloat() <= b.asFloat();
    }

    inline bool operator>(const Value& a, const Value& b) {
        if ((a.isBigInt() || a.isInt32() || a.isBool()) && (b.isBigInt() || b.isInt32() || b.isBool())) return a.asBigInt() > b.asBigInt();
        if (a.isObjType(ObjType::FRACTION) && b.isObjType(ObjType::FRACTION)) return static_cast<ObjFraction*>(a.asObj())->frac > static_cast<ObjFraction*>(b.asObj())->frac;
        if ((a.isObjType(ObjType::FRACTION) && (b.isNumber() || b.isBigInt())) || (b.isObjType(ObjType::FRACTION) && (a.isNumber() || a.isBigInt()))) {
            try {
                auto getF = [](const Value& v) { return v.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(v.asObj())->frac : (v.isFloat() ? Fraction::fromFloat(v.asFloatRaw()) : Fraction(v.asBigInt())); };
                return getF(a) > getF(b);
            } catch (...) { return a.asFloat() > b.asFloat(); }
        }
        if (a.isString() && b.isString()) return a.asString() > b.asString();
        return a.asFloat() > b.asFloat();
    }

    inline bool operator>=(const Value& a, const Value& b) {
        if ((a.isBigInt() || a.isInt32() || a.isBool()) && (b.isBigInt() || b.isInt32() || b.isBool())) return a.asBigInt() >= b.asBigInt();
        if (a.isObjType(ObjType::FRACTION) && b.isObjType(ObjType::FRACTION)) return static_cast<ObjFraction*>(a.asObj())->frac >= static_cast<ObjFraction*>(b.asObj())->frac;
        if ((a.isObjType(ObjType::FRACTION) && (b.isNumber() || b.isBigInt())) || (b.isObjType(ObjType::FRACTION) && (a.isNumber() || a.isBigInt()))) {
            try {
                auto getF = [](const Value& v) { return v.isObjType(ObjType::FRACTION) ? static_cast<ObjFraction*>(v.asObj())->frac : (v.isFloat() ? Fraction::fromFloat(v.asFloatRaw()) : Fraction(v.asBigInt())); };
                return getF(a) >= getF(b);
            } catch (...) { return a.asFloat() >= b.asFloat(); }
        }
        if (a.isString() && b.isString()) return a.asString() >= b.asString();
        return a.asFloat() >= b.asFloat();
    }

    inline Value operator%(const Value& lhs, const Value& rhs) {
        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            if (b == 0) errModByZero();
            if (a == -2147483648 && b == -1) return Value::fromInt32(0);
            return Value::fromInt32(a % b);
        }
        if (lhs.isNumber() && rhs.isNumber()) {
            double b = rhs.asNumber();
            if (b == 0.0) errModByZero();
            return Value(std::fmod(lhs.asNumber(), b));
        }
        
        bool rhsIsRealScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION);
            if (lhs.isObjType(ObjType::REAL_MATRIX) && rhsIsRealScalar) {
                double b = rhs.asFloat();
                if (b == 0.0) errModByZero();
                const auto& a = static_cast<ObjRealMatrix*>(lhs.asObj())->mat;
                RealMatrix res(a.getRows(), a.getCols());
                for (int i = 0; i < a.getRows(); ++i)
                    for (int j = 0; j < a.getCols(); ++j)
                        res(i, j) = std::fmod(a(i, j), b);
                return Value(res);
            }
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhsIsRealScalar) {
                double b = rhs.asFloat();
                if (b == 0.0) errModByZero();
                const auto& a = static_cast<ObjComplexMatrix*>(lhs.asObj())->mat;
                ComplexMatrix res(a.getRows(), a.getCols());
                for (int i = 0; i < a.getRows(); ++i)
                    for (int j = 0; j < a.getCols(); ++j)
                        res(i, j) = Complex(std::fmod(a(i, j).real, b), std::fmod(a(i, j).imag, b));
                return Value(res);
            }


            bool lhsIsExactInt = lhs.isBigInt() || lhs.isInt32();
            bool rhsIsExactInt = rhs.isBigInt() || rhs.isInt32();
            if (lhsIsExactInt && rhsIsExactInt) return Value(lhs.asBigInt() % rhs.asBigInt());
            if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac % static_cast<ObjFraction*>(rhs.asObj())->frac);
            if (lhs.isObjType(ObjType::FRACTION) && rhsIsExactInt) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac % Fraction(rhs.asBigInt()));
            if (lhsIsExactInt && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(Fraction(lhs.asBigInt()) % static_cast<ObjFraction*>(rhs.asObj())->frac);
        
        JC2_THROW(TypeError, "Modulo not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value operator&(const Value& lhs, const Value& rhs) {
        auto promoteToType = [](const Value& v) -> ObjTypeDef* {
            if (v.isType()) return static_cast<ObjTypeDef*>(v.asObj());
            if (v.isClass()) {
                return internType({static_cast<ObjClass*>(v.asObj())});
            }
            return nullptr;
        };
        ObjTypeDef* lType = promoteToType(lhs);
        ObjTypeDef* rType = promoteToType(rhs);
        if (lType && rType) {
            std::vector<std::variant<BuiltinType, ObjClass*>> newTypes;
            for (const auto& t : lType->types) {
                if (std::find(rType->types.begin(), rType->types.end(), t) != rType->types.end()) {
                    newTypes.push_back(t);
                }
            }
            return Value(internType(std::move(newTypes)));
        }

        if (lhs.isObjType(ObjType::SET) && rhs.isObjType(ObjType::SET)) {
            ObjSet* s1 = static_cast<ObjSet*>(lhs.asObj());
            ObjSet* s2 = static_cast<ObjSet*>(rhs.asObj());
            ObjSet* res = GcHeap::get().allocate<ObjSet>();
            for (size_t _i = 0; _i < s1->elements.size(); ++_i) { if (!s1->isAlive(_i)) continue; const auto& val = s1->elements[_i];
                if (s2->keys.find(val) != s2->keys.end()) {
                    res->add(val);
                }
            }
            return Value(res);
        }
        
        if (lhs.isInt32() && rhs.isInt32()) return Value::fromInt32(lhs.asInt32() & rhs.asInt32());
        
        bool lhsIsInt = lhs.isInt32() || lhs.isBigInt() || lhs.isBool();
        bool rhsIsInt = rhs.isInt32() || rhs.isBigInt() || rhs.isBool();
        if (lhsIsInt && rhsIsInt) {
            BigInt lVal = lhs.isBool() ? BigInt(lhs.asBool() ? 1 : 0) : lhs.asBigInt();
            BigInt rVal = rhs.isBool() ? BigInt(rhs.asBool() ? 1 : 0) : rhs.asBigInt();
            BigInt res = BaseNum(lVal, 2).bitAnd(BaseNum(rVal, 2)).getValue();
            return Value(res);
        }
        JC2_THROW(TypeError, "Bitwise/Set AND '&' not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value operator<<(const Value& lhs, const Value& rhs) {
        int shift = static_cast<int>(std::round(rhs.asFloat()));
        if (shift < 0) errNegShift();
        if (lhs.isInt32()) {
            int32_t v = lhs.asInt32();
            if (v == 0) return Value::fromInt32(0);
            if (shift < 31) {
                int64_t res = static_cast<int64_t>(v) << shift;
                if (res >= -2147483648LL && res <= 2147483647LL) {
                    return Value::fromInt32(static_cast<int32_t>(res));
                }
            }
        }
        bool lhsIsInt = lhs.isInt32() || lhs.isBigInt() || lhs.isBool();
        if (lhsIsInt) {
            BigInt lVal = lhs.isBool() ? BigInt(lhs.asBool() ? 1 : 0) : lhs.asBigInt();
            return Value(lVal * BigInt(2).pow(shift));
        }
        JC2_THROW(TypeError, "Bitwise SHIFT LEFT '<<' not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value operator>>(const Value& lhs, const Value& rhs) {
        int shift = static_cast<int>(std::round(rhs.asFloat()));
        if (shift < 0) errNegShift();
        if (lhs.isInt32()) {
            int32_t v = lhs.asInt32();
            if (shift < 31) return Value::fromInt32(v >> shift);
            return Value::fromInt32(v < 0 ? -1 : 0);
        }
        bool lhsIsInt = lhs.isInt32() || lhs.isBigInt() || lhs.isBool();
        if (lhsIsInt) {
            BigInt lVal = lhs.isBool() ? BigInt(lhs.asBool() ? 1 : 0) : lhs.asBigInt();
            BigInt divisor = BigInt(2).pow(shift);
            BigInt res = lVal / divisor;
            if (lVal.isNegative() && !(lVal % divisor).isZero()) {
                res = res - BigInt(1);
            }
            return Value(res);
        }
        JC2_THROW(TypeError, "Bitwise SHIFT RIGHT '>>' not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value operator|(const Value& lhs, const Value& rhs) {
        auto promoteToType = [](const Value& v) -> ObjTypeDef* {
            if (v.isType()) return static_cast<ObjTypeDef*>(v.asObj());
            if (v.isClass()) {
                return internType({static_cast<ObjClass*>(v.asObj())});
            }
            return nullptr;
        };
        ObjTypeDef* lType = promoteToType(lhs);
        ObjTypeDef* rType = promoteToType(rhs);
        if (lType && rType) {
            std::vector<std::variant<BuiltinType, ObjClass*>> newTypes = lType->types;
            newTypes.insert(newTypes.end(), rType->types.begin(), rType->types.end());
            return Value(internType(std::move(newTypes)));
        }

        if (lhs.isObjType(ObjType::SET) && rhs.isObjType(ObjType::SET)) {
            ObjSet* s1 = static_cast<ObjSet*>(lhs.asObj());
            ObjSet* s2 = static_cast<ObjSet*>(rhs.asObj());
            ObjSet* res = GcHeap::get().allocate<ObjSet>();
            for (size_t _i = 0; _i < s1->elements.size(); ++_i) { if (!s1->isAlive(_i)) continue; const auto& val = s1->elements[_i]; res->add(val); }
            for (size_t _i = 0; _i < s2->elements.size(); ++_i) { if (!s2->isAlive(_i)) continue; const auto& val = s2->elements[_i]; res->add(val); }
            return Value(res);
        }
        
        if (lhs.isInt32() && rhs.isInt32()) return Value::fromInt32(lhs.asInt32() | rhs.asInt32());
        
        bool lhsIsInt = lhs.isInt32() || lhs.isBigInt() || lhs.isBool();
        bool rhsIsInt = rhs.isInt32() || rhs.isBigInt() || rhs.isBool();
        if (lhsIsInt && rhsIsInt) {
            BigInt lVal = lhs.isBool() ? BigInt(lhs.asBool() ? 1 : 0) : lhs.asBigInt();
            BigInt rVal = rhs.isBool() ? BigInt(rhs.asBool() ? 1 : 0) : rhs.asBigInt();
            BigInt res = BaseNum(lVal, 2).bitOr(BaseNum(rVal, 2)).getValue();
            return Value(res);
        }
        JC2_THROW(TypeError, "Bitwise/Set OR '|' not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value bitXor(const Value& lhs, const Value& rhs) {
        if (lhs.isInt32() && rhs.isInt32()) return Value::fromInt32(lhs.asInt32() ^ rhs.asInt32());
        
        if (lhs.isObjType(ObjType::SET) && rhs.isObjType(ObjType::SET)) {
            ObjSet* s1 = static_cast<ObjSet*>(lhs.asObj());
            ObjSet* s2 = static_cast<ObjSet*>(rhs.asObj());
            ObjSet* res = GcHeap::get().allocate<ObjSet>();
            for (size_t _i = 0; _i < s1->elements.size(); ++_i) { if (!s1->isAlive(_i)) continue; const auto& val = s1->elements[_i];
                if (s2->keys.find(val) == s2->keys.end()) {
                    res->add(val);
                }
            }
            for (size_t _i = 0; _i < s2->elements.size(); ++_i) { if (!s2->isAlive(_i)) continue; const auto& val = s2->elements[_i];
                if (s1->keys.find(val) == s1->keys.end()) {
                    res->add(val);
                }
            }
            return Value(res);
        }
        
        bool lhsIsInt = lhs.isInt32() || lhs.isBigInt() || lhs.isBool();
        bool rhsIsInt = rhs.isInt32() || rhs.isBigInt() || rhs.isBool();
        if (lhsIsInt && rhsIsInt) {
            BigInt lVal = lhs.isBool() ? BigInt(lhs.asBool() ? 1 : 0) : lhs.asBigInt();
            BigInt rVal = rhs.isBool() ? BigInt(rhs.asBool() ? 1 : 0) : rhs.asBigInt();
            BigInt res = BaseNum(lVal, 2).bitXor(BaseNum(rVal, 2)).getValue();
            return Value(res);
        }
        JC2_THROW(TypeError, "Bitwise/Set XOR '^^' not supported for '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value ldivide(const Value& lhs, const Value& rhs) {
        if (lhs.isObjType(ObjType::SYM_MATRIX)) {
            return Value(lhs.asSymMatrix().inverse()) * rhs;
        }
        if (lhs.isObjType(ObjType::REAL_MATRIX)) {
            return Value(lhs.asRealMatrix().inverse()) * rhs;
        }
        if (lhs.isObjType(ObjType::COMPLEX_MATRIX)) {
            return Value(lhs.asComplexMatrix().inverse()) * rhs;
        }
        return rhs / lhs;
    }

    inline Value idivide(const Value& lhs, const Value& rhs) {
        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            if (b == 0) errDivByZero();
            if (a == -2147483648 && b == -1) return Value(BigInt(2147483648LL));
            return Value::fromInt32(a / b);
        }
        if (lhs.isNumber() && rhs.isNumber()) {
            double b = rhs.asNumber();
            if (b == 0.0) errDivByZero();
            return Value(std::trunc(lhs.asNumber() / b));
        }
        
        bool lhsIsExactInt = lhs.isBigInt() || lhs.isInt32();
        bool rhsIsExactInt = rhs.isBigInt() || rhs.isInt32();
        if (lhsIsExactInt && rhsIsExactInt) {
            BigInt a = lhs.asBigInt();
            BigInt b = rhs.asBigInt();
            if (b.isZero()) errDivByZero();
            return Value(a / b);
        }
        
        if (lhs.isFloat() || rhs.isFloat() || lhs.isObjType(ObjType::FRACTION) || rhs.isObjType(ObjType::FRACTION)) {
            double b = rhs.asFloat();
            if (b == 0.0) errDivByZero();
            return Value(std::trunc(lhs.asFloat() / b));
        }
        
        JC2_THROW(TypeError, "Cannot integer divide '" + lhs.typeName() + "' by '" + rhs.typeName() + "'.");
    }

    struct ObjClosure : public Obj {
        std::vector<std::string> paramNames;
        std::vector<bool> isRef;
        std::vector<bool> isConst;             // ★ 位置参数 const
        std::string rawBody;
        std::shared_ptr<Expr> body;
        
        // ★ 扁平化存储上值，彻底抛弃 std::vector 和 std::shared_ptr
        ObjUpVal** upvalues = nullptr;
        int upvalueCount = 0;

        Value* paramTypes = nullptr;
        int paramTypesCount = 0;
        Value returnType = Value::none();

        std::any nativeFn;
        int compiledFnIndex = -1;
        std::vector<Value> defaultValues;
        std::string restName;                 // ★ rest 参数名（空 = 无）
        std::vector<std::string> kwargNames;  // ★ 仅关键字参数名
        std::vector<bool> kwargIsRef;         // ★ 仅关键字 ref
        std::vector<bool> kwargIsConst;       // ★ 仅关键字 const
        std::string kwargsName;               // ★ kwargs 参数名（空 = 无）
        std::vector<bool> kwargHasDefault;    // ★ 每个仅关键字是否有默认值
        std::vector<std::string> kwargDefaultValueTexts; // ★ 仅关键字默认值文本（与 kwargHasDefault 的 true 对齐）
        bool isTokenMacro = false; // ★ 新增：标记是否为 Token 宏
        bool is_local = false; // ★ 新增：标记是否为私有方法
        bool padOptionals = false; // ★ regMethod 注册的原型方法：调用前把未传的尾部可选形参补成 uninit

        ObjClass* owner_class = nullptr; // ★ 新增：闭包定义时所在的类（用于私有属性访问控制）

        int minArgs() const {
            int count = static_cast<int>(paramNames.size());
            count -= static_cast<int>(defaultValues.size());
            return count < 0 ? 0 : count;
        }
        int maxArgs() const { 
            int count = static_cast<int>(paramNames.size());
            return count;
        }

        // ★ 补齐未传的尾部可选形参：native 用 args[i].isUninit() 判定"该参数没传"
        //   （defaultValues 由 regMethod 的 defaultCount 写入）。不补则调用方读 args[i]
        //   会越界（UB）——实测 substr(2) 返回空串、find(sub) 侥幸正确。
        //   只对 regMethod 注册的原型方法生效（padOptionals）：reg()/regModule() 的多 arity
        //   native（ones/zeros/cas.integ…）靠 args.size() 区分重载，补位会改变判定。
        void padOptionalArgs(std::vector<Value>& args) const {
            if (!padOptionals || defaultValues.empty()) return;
            while (args.size() < paramNames.size()) args.push_back(Value::uninit());
        }
        bool acceptsArgCount(int n) const { return n >= minArgs() && (!restName.empty() || n <= maxArgs()); }
        bool hasRef() const { for (bool b : isRef) if (b) return true; return false; }
        // ★ 从「后 count 个有默认值」转换成逐项标记（builtin 注册用）
        void setKwargDefaultsFromCount(int count) {
            kwargHasDefault.assign(kwargNames.size(), false);
            int n = static_cast<int>(kwargNames.size());
            for (int i = 0; i < count && i < n; ++i) kwargHasDefault[n - 1 - i] = true;
        }
        bool hasCaptures() const { return upvalueCount > 0; }
        bool isNative() const { return nativeFn.has_value(); }
        bool isBytecode() const { return compiledFnIndex >= 0; }

        ObjClosure(std::vector<std::string> paramNames, std::vector<bool> isRef,
            std::string rawBody, std::shared_ptr<Expr> body, std::string restName = "")
            : paramNames(std::move(paramNames)), isRef(std::move(isRef)),
            rawBody(std::move(rawBody)), body(std::move(body)), restName(std::move(restName)) {
            type = ObjType::CLOSURE;
        }

        ~ObjClosure() {
            if (upvalues) delete[] upvalues;
            if (paramTypes) delete[] paramTypes;
        }

        void clear() override {
            defaultValues.clear();
            nativeFn.reset();
            returnType = Value::none();
            if (paramTypes) {
                for (int i = 0; i < paramTypesCount; ++i) {
                    paramTypes[i] = Value::none();
                }
            }
            // 注意：upvalues 数组的清理交给析构函数，这里不需要清空，GC 会处理 ObjUpVal
        }

        std::string toString() const {
            std::string params;
            for (size_t i = 0; i < paramNames.size(); ++i) {
                if (i > 0) params += ", ";
                if (i < isConst.size() && isConst[i]) params += "const ";
                if (i < isRef.size() && isRef[i]) params += "ref ";
                params += paramNames[i];
            }
            if (!restName.empty()) {
                if (!params.empty()) params += ", ";
                params += "..." + restName;
            }
            if (!kwargNames.empty() || !kwargsName.empty()) {
                params += "; ";
                int defaultTextIdx = 0;
                for (size_t i = 0; i < kwargNames.size(); ++i) {
                    if (i > 0) params += ", ";
                    if (i < kwargIsConst.size() && kwargIsConst[i]) params += "const ";
                    if (i < kwargIsRef.size() && kwargIsRef[i]) params += "ref ";
                    params += kwargNames[i];
                    if (i < kwargHasDefault.size() && kwargHasDefault[i]) {
                        if (defaultTextIdx < static_cast<int>(kwargDefaultValueTexts.size())) {
                            params += " = " + kwargDefaultValueTexts[defaultTextIdx];
                        }
                        defaultTextIdx++;
                    }
                }
                if (!kwargsName.empty()) {
                    if (!kwargNames.empty()) params += ", ";
                    params += "..." + kwargsName;
                }
            }
            if (isNative() && !isBytecode()) return "<function " + rawBody + "(" + params + ")>";
            return "<function(" + params + ")>";
        }
    };

    struct ErrorSignal : public std::runtime_error {
        std::string message;
        explicit ErrorSignal(const std::string& msg) : std::runtime_error(msg), message(msg) {}
    };

    struct StackTracedException : public std::runtime_error {
        std::string rawMessage;

        StackTracedException(const std::string& raw, const std::string& fullTraceText)
            : std::runtime_error(fullTraceText), rawMessage(raw) {}
    };

    inline bool Value::isHashable() const {
        static thread_local std::vector<const void*> visited;
        if (isNumber() || isBool() || isNone() || isUninit()) return true;
        Obj* obj = asObj();
        switch (obj->type) {
            case ObjType::STRING:
            case ObjType::BIGINT:
            case ObjType::FRACTION:
            case ObjType::COMPLEX:
            case ObjType::REAL_MATRIX:
            case ObjType::COMPLEX_MATRIX:
            case ObjType::SYM_MATRIX:
            case ObjType::CLASS:
            case ObjType::SYMBOLIC:
            case ObjType::CLOSURE:
            case ObjType::NAMESPACE:
            case ObjType::SUPER_PROXY:
            case ObjType::UPVALUE:
            case ObjType::TYPE_DEF:
            case ObjType::SLICE:
                return true;
            case ObjType::LIST: {
                ObjList* list = static_cast<ObjList*>(obj);
                if (!list->is_frozen) return false;
                if (list->is_hashable_cached) return true;
                RecursionGuard guard(visited, list);
                if (guard.isCycle) return true;
                for (const auto& e : list->vec) {
                    try { if (!e.isHashable()) return false; } catch (...) { return false; }
                }
                list->is_hashable_cached = true;
                return true;
            }
            case ObjType::DICT: {
                ObjDict* dict = static_cast<ObjDict*>(obj);
                if (!dict->is_frozen) return false;
                if (dict->is_hashable_cached) return true;
                RecursionGuard guard(visited, dict);
                if (guard.isCycle) return true;
                for (size_t _i = 0; _i < dict->elements.size(); ++_i) { if (!dict->isAlive(_i)) continue; const auto& [k, v] = dict->elements[_i];
                    try { if (!v.isHashable()) return false; } catch (...) { return false; }
                }
                dict->is_hashable_cached = true;
                return true;
            }
            case ObjType::SET: {
                ObjSet* set = static_cast<ObjSet*>(obj);
                if (!set->is_frozen) return false;
                if (set->is_hashable_cached) return true;
                RecursionGuard guard(visited, set);
                if (guard.isCycle) return true;
                for (size_t _i = 0; _i < set->elements.size(); ++_i) { if (!set->isAlive(_i)) continue; const auto& v = set->elements[_i];
                    try { if (!v.isHashable()) return false; } catch (...) { return false; }
                }
                set->is_hashable_cached = true;
                return true;
            }
            case ObjType::INSTANCE: {
                ObjInstance* inst = static_cast<ObjInstance*>(obj);
                if (inst->is_hashable_cached) return true;
                RecursionGuard guard(visited, inst);
                if (guard.isCycle) return true;
                auto c = inst->classDef;
                while (c) {
                    // ★ 类袋子分两张表（OOP_MODEL_DESIGN.md §2.6）：实例方法住在 members，
                    //   static 住 properties —— 这里必须两张都看，否则定义了 __hash__ 也报不可哈希。
                    if (c->members.count("__hash__") || c->properties.count("__hash__")) {
                        inst->is_hashable_cached = true;
                        return true;
                    }
                    c = c->parent;
                }
                if (inst->is_frozen) {
                    bool ok = true;
                    inst->ownForEach([&](const std::string&, const PropertyDescriptor& prop) {
                        if (!ok) return;
                        try { if (!prop.val.isHashable()) ok = false; } catch (...) { ok = false; }
                    });
                    inst->forEachPrivate([&](const ObjClass*, const std::string&, const PropertyDescriptor& prop) {
                        if (!ok) return;
                        try { if (!prop.val.isHashable()) ok = false; } catch (...) { ok = false; }
                    });
                    if (!ok) return false;
                    inst->is_hashable_cached = true;
                    return true;
                }
                return false; // 未冻结的普通实例不可哈希（防止冻结后哈希算法突变导致字典损坏）
            }
        }
        return false;
    }

    inline bool Value::truthy() const {
        if (isNone()) return false;
        if (isUninit()) return false;
        if (isBool()) return asBool();
        if (isInt32()) return asInt32() != 0;
        if (isFloat()) {
            double d = asFloatRaw();
            return d != 0.0 && !std::isnan(d);
        }
        Obj* obj = asObj();
        switch (obj->type) {
            case ObjType::BIGINT: return !static_cast<ObjBigInt*>(obj)->num.isZero();
            case ObjType::COMPLEX: {
                const auto& c = static_cast<ObjComplex*>(obj)->comp;
                return c.real != 0.0 || c.imag != 0.0;
            }
            case ObjType::FRACTION: return !static_cast<ObjFraction*>(obj)->frac.getNum().isZero();
            case ObjType::STRING: return !static_cast<ObjString*>(obj)->str.empty();
            case ObjType::LIST: return !static_cast<ObjList*>(obj)->vec.empty();
            case ObjType::DICT: return static_cast<ObjDict*>(obj)->liveSize() != 0;
            case ObjType::SET: return static_cast<ObjSet*>(obj)->liveSize() != 0;
            case ObjType::SYMBOLIC: return !static_cast<ObjSym*>(obj)->sym.isZero();
            case ObjType::SYM_MATRIX: return static_cast<ObjSymMatrix*>(obj)->mat.getRows() * static_cast<ObjSymMatrix*>(obj)->mat.getCols() > 0;
            // 空矩阵为假：与 SYM_MATRIX 同口径。此前 REAL/COMPLEX 矩阵没有 case，
            // 落到 default 恒为 true，于是 zeros(1,0) 之类被判为真。
            case ObjType::REAL_MATRIX:    return static_cast<ObjRealMatrix*>(obj)->mat.getRows()    * static_cast<ObjRealMatrix*>(obj)->mat.getCols()    > 0;
            case ObjType::COMPLEX_MATRIX: return static_cast<ObjComplexMatrix*>(obj)->mat.getRows() * static_cast<ObjComplexMatrix*>(obj)->mat.getCols() > 0;
            case ObjType::NAMESPACE: return true;
            case ObjType::SLICE: return true;
            case ObjType::INSTANCE: {
                auto inst = static_cast<ObjInstance*>(obj);
                auto [found, res] = invokeDunder(inst, "__bool__");
                if (found) {
                    if (res.isBool()) return res.asBool();
                    if (res.isNumber()) return res.asFloat() != 0.0;
                    return res.truthy();
                }
                return true;
            }
            default: return true;
        }
    }

    // ── 跨表示矩阵：实数 / 复数 / 符号三种矩阵在语言层是同一个类型（matrix 的类型
    //    联合），跨表示等值需要逐元素按标量规则比较，故统一取元素为 Value。──
    inline bool isMatrixObjType(ObjType t) {
        return t == ObjType::REAL_MATRIX || t == ObjType::COMPLEX_MATRIX || t == ObjType::SYM_MATRIX;
    }

    inline bool matrixDimsOf(Obj* m, int& rows, int& cols) {
        switch (m->type) {
            case ObjType::REAL_MATRIX:    { const auto& a = static_cast<ObjRealMatrix*>(m)->mat;    rows = a.getRows(); cols = a.getCols(); return true; }
            case ObjType::COMPLEX_MATRIX: { const auto& a = static_cast<ObjComplexMatrix*>(m)->mat; rows = a.getRows(); cols = a.getCols(); return true; }
            case ObjType::SYM_MATRIX:     { const auto& a = static_cast<ObjSymMatrix*>(m)->mat;     rows = a.getRows(); cols = a.getCols(); return true; }
            default: return false;
        }
    }

    inline Value matrixElementValue(Obj* m, int i, int j) {
        switch (m->type) {
            case ObjType::REAL_MATRIX:    return Value(static_cast<ObjRealMatrix*>(m)->mat(i, j));
            case ObjType::COMPLEX_MATRIX: return Value(static_cast<ObjComplexMatrix*>(m)->mat(i, j));
            case ObjType::SYM_MATRIX:     return Value(static_cast<ObjSymMatrix*>(m)->mat(i, j));
            default: return Value::none();
        }
    }

    // 跨表示矩阵等值：同形状 + 逐元素按 Value 的标量规则比。
    // 标量 1 == 1+0i、符号 1 == 1.0，故虚部全为 0 的复数矩阵、以及符号矩阵
    // 都能与等值的实数矩阵相等。
    inline bool crossTypeMatrixEquals(Obj* lobj, Obj* robj) {
        int lr = 0, lc = 0, rr = 0, rc = 0;
        if (!matrixDimsOf(lobj, lr, lc) || !matrixDimsOf(robj, rr, rc)) return false;
        if (lr != rr || lc != rc) return false;
        for (int i = 0; i < lr; ++i)
            for (int j = 0; j < lc; ++j)
                if (!Value::equals(matrixElementValue(lobj, i, j), matrixElementValue(robj, i, j))) return false;
        return true;
    }

    // 三种矩阵共用同一个 seed：跨表示相等要求"相等 ⇒ 等哈希"，
    // 按类型分 seed 会让等值的实数/复数/符号矩阵哈希不同。
    inline constexpr size_t kMatrixHashSeed = 0x4A7C2E9B5D3F8160ULL;

    inline bool Value::equals(const Value& lhs, const Value& rhs) {
        if (lhs.as_bits == rhs.as_bits) return true;

        // 防循环递归锁
        static thread_local std::vector<std::pair<const void*, const void*>> comparingPairs;
        struct CompGuard {
            std::vector<std::pair<const void*, const void*>>& vec;
            CompGuard(std::vector<std::pair<const void*, const void*>>& v, const std::pair<const void*, const void*>& p) : vec(v) { vec.push_back(p); }
            ~CompGuard() { vec.pop_back(); }
        };

        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            return a == b;
        }
        if (lhs.isNumber() && rhs.isNumber()) return lhs.asNumber() == rhs.asNumber();
        if (lhs.isNone() || rhs.isNone()) return false;
        if (lhs.isUninit() || rhs.isUninit()) return false;

        // 同类型快速通道
        if (lhs.isType() && rhs.isClass()) {
            auto td = static_cast<ObjTypeDef*>(lhs.asObj());
            return td->types.size() == 1 && std::holds_alternative<ObjClass*>(td->types[0]) && std::get<ObjClass*>(td->types[0]) == static_cast<ObjClass*>(rhs.asObj());
        }
        if (rhs.isType() && lhs.isClass()) {
            auto td = static_cast<ObjTypeDef*>(rhs.asObj());
            return td->types.size() == 1 && std::holds_alternative<ObjClass*>(td->types[0]) && std::get<ObjClass*>(td->types[0]) == static_cast<ObjClass*>(lhs.asObj());
        }

        // ★ 符号 vs 原生数值：两侧树形不同（ObjSym vs int/float/BigInt/Fraction），
        //   上面那个"同类型才比较"的开关走不到，曾直接判 false —— 于是
        //   `cas.i()^2 == -1` 为假（打印却是 -1）。这里把原生一侧提升为符号树再比，
        //   复用 SymExpr::operator== 的结构/代数等价判定。
        if (lhs.isSymbolic() && (rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex())) {
            return static_cast<ObjSym*>(lhs.asObj())->sym == rhs.asSymbolic();
        }
        if (rhs.isSymbolic() && (lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex())) {
            return lhs.asSymbolic() == static_cast<ObjSym*>(rhs.asObj())->sym;
        }

        // ★ 跨表示矩阵等值：实数 / 复数 / 符号两两可比（同类型走下面原有的分支）
        if (lhs.isObj() && rhs.isObj()
            && isMatrixObjType(lhs.asObj()->type) && isMatrixObjType(rhs.asObj()->type)
            && lhs.asObj()->type != rhs.asObj()->type) {
            return crossTypeMatrixEquals(lhs.asObj(), rhs.asObj());
        }

        if (lhs.isObj() && rhs.isObj() && lhs.asObj()->type == rhs.asObj()->type) {
            Obj* lobj = lhs.asObj();
            Obj* robj = rhs.asObj();
            if (lobj == robj) return true; // ★ 极速通道：同一对象直接返回 true
            switch (lobj->type) {
                case ObjType::STRING: return lobj == robj; // ★ 字符串驻留池，直接比较指针
                case ObjType::BIGINT: return static_cast<ObjBigInt*>(lobj)->num == static_cast<ObjBigInt*>(robj)->num;
                case ObjType::COMPLEX: return static_cast<ObjComplex*>(lobj)->comp == static_cast<ObjComplex*>(robj)->comp;
                case ObjType::FRACTION: return static_cast<ObjFraction*>(lobj)->frac == static_cast<ObjFraction*>(robj)->frac;
                case ObjType::SYMBOLIC: return static_cast<ObjSym*>(lobj)->sym == static_cast<ObjSym*>(robj)->sym;
                case ObjType::REAL_MATRIX: {
                    const auto& a = static_cast<ObjRealMatrix*>(lobj)->mat;
                    const auto& b = static_cast<ObjRealMatrix*>(robj)->mat;
                    if (a.getRows() != b.getRows() || a.getCols() != b.getCols()) return false;
                    for (int i = 0; i < a.getRows(); ++i)
                        for (int j = 0; j < a.getCols(); ++j)
                            if (a(i, j) != b(i, j)) return false;
                    return true;
                }
                case ObjType::COMPLEX_MATRIX: {
                    const auto& a = static_cast<ObjComplexMatrix*>(lobj)->mat;
                    const auto& b = static_cast<ObjComplexMatrix*>(robj)->mat;
                    if (a.getRows() != b.getRows() || a.getCols() != b.getCols()) return false;
                    for (int i = 0; i < a.getRows(); ++i)
                        for (int j = 0; j < a.getCols(); ++j)
                            if (!(a(i, j) == b(i, j))) return false;
                    return true;
                }
                case ObjType::SYM_MATRIX: {
                    const auto& a = static_cast<ObjSymMatrix*>(lobj)->mat;
                    const auto& b = static_cast<ObjSymMatrix*>(robj)->mat;
                    if (a.getRows() != b.getRows() || a.getCols() != b.getCols()) return false;
                    for (int i = 0; i < a.getRows(); ++i)
                        for (int j = 0; j < a.getCols(); ++j)
                            if (a(i, j) != b(i, j)) return false;
                    return true;
                }
                case ObjType::LIST: {
                    const auto& a = static_cast<ObjList*>(lobj)->vec;
                    const auto& b = static_cast<ObjList*>(robj)->vec;
                    if (a.size() != b.size()) return false;
                    auto pair = lobj < robj ? std::make_pair((const void*)lobj, (const void*)robj) : std::make_pair((const void*)robj, (const void*)lobj);
                    if (std::find(comparingPairs.begin(), comparingPairs.end(), pair) != comparingPairs.end()) return true;
                    CompGuard guard(comparingPairs, pair);
                    bool eq = true;
                    for (size_t i = 0; i < a.size(); ++i) {
                        try { if (!equals(a[i], b[i])) { eq = false; break; } }
                        catch (...) { eq = false; break; }
                    }
                    return eq;
                }
                case ObjType::DICT: {
                    auto a = static_cast<ObjDict*>(lobj);
                    auto b = static_cast<ObjDict*>(robj);
                    if (a->liveSize() != b->liveSize()) return false;
                    auto pair = lobj < robj ? std::make_pair((const void*)lobj, (const void*)robj) : std::make_pair((const void*)robj, (const void*)lobj);
                    if (std::find(comparingPairs.begin(), comparingPairs.end(), pair) != comparingPairs.end()) return true;
                    CompGuard guard(comparingPairs, pair);
                    bool eq = true;
                    for (size_t _i = 0; _i < a->elements.size(); ++_i) { if (!a->isAlive(_i)) continue; const auto& [key, val] = a->elements[_i];
                        auto it = b->keyMap.find(key);
                        if (it == b->keyMap.end()) { eq = false; break; }
                        try { if (!equals(val, b->elements[it->second].second)) { eq = false; break; } }
                        catch (...) { eq = false; break; }
                    }
                    return eq;
                }
                case ObjType::SET: {
                    auto a = static_cast<ObjSet*>(lobj);
                    auto b = static_cast<ObjSet*>(robj);
                    if (a->liveSize() != b->liveSize()) return false;
                    for (size_t _i = 0; _i < a->elements.size(); ++_i) { if (!a->isAlive(_i)) continue; const auto& val = a->elements[_i];
                        if (b->keys.find(val) == b->keys.end()) return false;
                    }
                    return true;
                }
                case ObjType::INSTANCE: {
                    auto inst1 = static_cast<ObjInstance*>(lobj);
                    auto [found, res] = invokeDunder(inst1, "__eq__", {rhs});
                    if (found) return res.truthy();
                    auto inst2 = static_cast<ObjInstance*>(robj);
                    if (inst1->is_frozen && inst2->is_frozen && inst1->classDef == inst2->classDef) {
                        if (inst1->ownSize() != inst2->ownSize()) return false;
                        // ★ 私有属性也参与判等（与公开属性同一口径），否则"仅私有状态不同"
                        //   的两个冻结实例会被误判相等。
                        if (inst1->privateSize() != inst2->privateSize()) return false;
                        
                        auto pair = lobj < robj ? std::make_pair((const void*)lobj, (const void*)robj) : std::make_pair((const void*)robj, (const void*)lobj);
                        if (std::find(comparingPairs.begin(), comparingPairs.end(), pair) != comparingPairs.end()) return true;
                        CompGuard guard(comparingPairs, pair);
                        
                        bool same = true;
                        inst1->ownForEach([&](const std::string& k, const PropertyDescriptor& prop1) {
                            if (!same) return;
                            const Value* other = inst2->ownGet(k);
                            if (!other) { same = false; return; }
                            try { if (!equals(prop1.val, *other)) same = false; }
                            catch (...) { same = false; }
                        });
                        if (!same) return false;
                        inst1->forEachPrivate([&](const ObjClass* owner, const std::string& name, const PropertyDescriptor& p1) {
                            if (!same) return;
                            const PropertyDescriptor* p2 = inst2->findPrivate(owner, name);
                            if (!p2) { same = false; return; }
                            try { if (!equals(p1.val, p2->val)) same = false; }
                            catch (...) { same = false; }
                        });
                        return same;
                    }
                    return false;
                }
                case ObjType::CLOSURE:
                case ObjType::CLASS:
                case ObjType::NAMESPACE:
                case ObjType::UPVALUE:
                    return false; // Pointer equality already checked
                case ObjType::SLICE: {
                    auto a = static_cast<ObjSlice*>(lobj);
                    auto b = static_cast<ObjSlice*>(robj);
                    return a->start == b->start && a->end == b->end && a->step == b->step;
                }
                case ObjType::TYPE_DEF:
                    return false; // Pointer equality already checked
                case ObjType::SUPER_PROXY: {
                    auto sp1 = static_cast<ObjSuper*>(lobj);
                    auto sp2 = static_cast<ObjSuper*>(robj);
                    return sp1->instance == sp2->instance && sp1->parentClass == sp2->parentClass;
                }
            }
        }

        // 跨类型兼容比较
        if (lhs.isObjType(ObjType::BIGINT) && rhs.isObjType(ObjType::FRACTION))
            return Fraction(static_cast<ObjBigInt*>(lhs.asObj())->num) == static_cast<ObjFraction*>(rhs.asObj())->frac;
        if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::BIGINT))
            return static_cast<ObjFraction*>(lhs.asObj())->frac == Fraction(static_cast<ObjBigInt*>(rhs.asObj())->num);
        if ((lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) ||
            (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX))) {
            try {
                ComplexMatrix a = lhs.asComplexMatrix(), b = rhs.asComplexMatrix();
                if (a.getRows() != b.getRows() || a.getCols() != b.getCols()) return false;
                for (int i = 0; i < a.getRows(); ++i)
                    for (int j = 0; j < a.getCols(); ++j)
                        if (!(a(i, j) == b(i, j))) return false;
                return true;
            }
            catch (...) { return false; }
        }
        if ((lhs.isObjType(ObjType::SYM_MATRIX) && (rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX))) ||
            (rhs.isObjType(ObjType::SYM_MATRIX) && (lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX)))) {
            try {
                SymMatrix a = lhs.asSymMatrix(), b = rhs.asSymMatrix();
                if (a.getRows() != b.getRows() || a.getCols() != b.getCols()) return false;
                for (int i = 0; i < a.getRows(); ++i)
                    for (int j = 0; j < a.getCols(); ++j)
                        if (a(i, j) != b(i, j)) return false;
                return true;
            }
            catch (...) { return false; }
        }

        if (lhs.isInstance()) {
            auto [found, res] = invokeDunder(lhs.asInstance(), "__eq__", {rhs});
            if (found) return res.truthy();
        }
        if (rhs.isInstance()) {
            auto [found, res] = invokeDunder(rhs.asInstance(), "__eq__", {lhs});
            if (found) return res.truthy();
        }


        auto getNumeric = [](const Value& v) -> std::optional<Complex> {
            try {
                if (v.isNumber()) return Complex(v.asNumber());
                if (v.isBool()) return Complex(v.asBool() ? 1.0 : 0.0);
                if (v.isObjType(ObjType::COMPLEX)) return static_cast<ObjComplex*>(v.asObj())->comp;
            } catch (...) {}
            return std::nullopt;
        };

        auto fractionEqualsDouble = [](const Fraction& f, double d) -> bool {
            if (!std::isfinite(d)) return false;
            try {
                return Fraction::fromFloat(d) == f;
            } catch (...) { return false; }
        };

        if (lhs.isObjType(ObjType::FRACTION) && !rhs.isObjType(ObjType::FRACTION)) {
            const Fraction& f = static_cast<ObjFraction*>(lhs.asObj())->frac;
            if (rhs.isNumber()) return fractionEqualsDouble(f, rhs.asNumber());
            if (rhs.isBool()) return fractionEqualsDouble(f, rhs.asBool() ? 1.0 : 0.0);
            if (rhs.isObjType(ObjType::COMPLEX)) {
                const auto& c = static_cast<ObjComplex*>(rhs.asObj())->comp;
                return c.imag == 0.0 && fractionEqualsDouble(f, c.real);
            }
        }
        if (rhs.isObjType(ObjType::FRACTION) && !lhs.isObjType(ObjType::FRACTION)) {
            const Fraction& f = static_cast<ObjFraction*>(rhs.asObj())->frac;
            if (lhs.isNumber()) return fractionEqualsDouble(f, lhs.asNumber());
            if (lhs.isBool()) return fractionEqualsDouble(f, lhs.asBool() ? 1.0 : 0.0);
            if (lhs.isObjType(ObjType::COMPLEX)) {
                const auto& c = static_cast<ObjComplex*>(lhs.asObj())->comp;
                return c.imag == 0.0 && fractionEqualsDouble(f, c.real);
            }
        }

        auto numL = getNumeric(lhs);
        auto numR = getNumeric(rhs);

        if (numL && numR) return *numL == *numR;

        if (lhs.isObjType(ObjType::BIGINT) && numR) {
            const BigInt& b = static_cast<ObjBigInt*>(lhs.asObj())->num;
            if (numR->imag != 0.0) return false;
            double d = numR->real;
            if (std::floor(d) != d) return false;
            if (std::abs(d) > 9007199254740992.0) return false;
            if (std::abs(d) < 9e15) return b == BigInt(static_cast<int64_t>(d));
            try { return b.toFloat() == d; } catch (...) { return false; }
        }
        if (rhs.isObjType(ObjType::BIGINT) && numL) {
            const BigInt& b = static_cast<ObjBigInt*>(rhs.asObj())->num;
            if (numL->imag != 0.0) return false;
            double d = numL->real;
            if (std::floor(d) != d) return false;
            if (std::abs(d) > 9007199254740992.0) return false;
            if (std::abs(d) < 9e15) return b == BigInt(static_cast<int64_t>(d));
            try { return b.toFloat() == d; } catch (...) { return false; }
        }

        return false;
    }

    inline std::string Value::typeName() const {
        if (isNone()) return "none_type";
        if (isUninit()) return "uninit";
        if (isBool()) return "bool";
        if (isInt32()) return "int";
        if (isFloat()) return "float";
        Obj* obj = asObj();
        switch (obj->type) {
            case ObjType::STRING: return "string";
            case ObjType::BIGINT: return "int";
            case ObjType::FRACTION: return "fraction";
            case ObjType::COMPLEX: return "complex";
            case ObjType::REAL_MATRIX: return "realmatrix";
            case ObjType::COMPLEX_MATRIX: return "complexmatrix";
            case ObjType::SYM_MATRIX: return "symmatrix";
            case ObjType::LIST: return "list";
            case ObjType::DICT: return "dict";
            case ObjType::SET: return "set";
            case ObjType::CLOSURE: return "function";
            case ObjType::CLASS: return "class_type";
            case ObjType::INSTANCE: {
                auto inst = static_cast<ObjInstance*>(obj);
                if (inst->classDef && !inst->classDef->name.empty()) return inst->classDef->name;
                return "instance";
            }
            case ObjType::SUPER_PROXY: return "super";
            case ObjType::SYMBOLIC: return "symbolic";
            case ObjType::NAMESPACE: return "namespace_type";
            case ObjType::UPVALUE: return "upvalue";
            case ObjType::TYPE_DEF: return "type";
            case ObjType::SLICE: return "slice";
            case ObjType::SPREAD: return "spread";
            case ObjType::TASK: return "task";
        }
        return "unknown";
    }

    inline Value Value::operator~() const {
        if (isInt32()) return Value::fromInt32(~asInt32());
        if (isBool()) return Value::fromInt32(~(asBool() ? 1 : 0));
        if (isBigInt()) return Value(-asBigInt() - BigInt(1));
        JC2_THROW(TypeError, "Bitwise NOT '~' not supported for '" + typeName() + "'.");
    }

    inline Value Value::operator-() const {
        if (isInt32()) {
            int32_t v = asInt32();
            if (v == -2147483648) return Value(BigInt(2147483648LL));
            return Value::fromInt32(-v);
        }
        if (isBool()) return Value::fromInt32(asBool() ? -1 : 0);
        if (isFloat()) return Value(-asFloatRaw());
        if (isObj()) {
            Obj* obj = asObj();
            switch (obj->type) {
                case ObjType::BIGINT: return Value(-static_cast<ObjBigInt*>(obj)->num);
                case ObjType::FRACTION: return Value(-static_cast<ObjFraction*>(obj)->frac);
                case ObjType::COMPLEX: return Value(-static_cast<ObjComplex*>(obj)->comp);
                case ObjType::REAL_MATRIX: return Value(-static_cast<ObjRealMatrix*>(obj)->mat);
                case ObjType::COMPLEX_MATRIX: return Value(-static_cast<ObjComplexMatrix*>(obj)->mat);
                case ObjType::SYM_MATRIX: return Value(-static_cast<ObjSymMatrix*>(obj)->mat);
                case ObjType::SYMBOLIC: return Value(-static_cast<ObjSym*>(obj)->sym);
                default: break;
            }
        }
        JC2_THROW(TypeError, "Cannot negate '" + typeName() + "'.");
    }

    inline Value operator+(const Value& lhs, const Value& rhs) {
        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            int64_t sum = static_cast<int64_t>(a) + b;
            if (sum >= -2147483648LL && sum <= 2147483647LL) return Value::fromInt32(static_cast<int32_t>(sum));
            return Value(BigInt(sum));
        }
        if (lhs.isNumber() && rhs.isNumber()) return Value(lhs.asNumber() + rhs.asNumber());
        if (lhs.isObjType(ObjType::STRING) && rhs.isObjType(ObjType::STRING)) {
            return Value(static_cast<ObjString*>(lhs.asObj())->str + static_cast<ObjString*>(rhs.asObj())->str);
        }
        if (lhs.isObjType(ObjType::LIST) && rhs.isObjType(ObjType::LIST)) {
            ObjList* l1 = static_cast<ObjList*>(lhs.asObj());
            ObjList* l2 = static_cast<ObjList*>(rhs.asObj());
            ObjList* res = GcHeap::get().allocate<ObjList>();
            res->vec.reserve(l1->vec.size() + l2->vec.size());
            res->vec.insert(res->vec.end(), l1->vec.begin(), l1->vec.end());
            res->vec.insert(res->vec.end(), l2->vec.begin(), l2->vec.end());
            return Value(res);
        }
        if (lhs.isObjType(ObjType::DICT) && rhs.isObjType(ObjType::DICT)) {
            ObjDict* d1 = static_cast<ObjDict*>(lhs.asObj());
            ObjDict* d2 = static_cast<ObjDict*>(rhs.asObj());
            ObjDict* res = GcHeap::get().allocate<ObjDict>();
            for (size_t _i = 0; _i < d1->elements.size(); ++_i) { if (!d1->isAlive(_i)) continue; const auto& [k, v] = d1->elements[_i];
                res->set(k, v);
            }
            for (size_t _i = 0; _i < d2->elements.size(); ++_i) { if (!d2->isAlive(_i)) continue; const auto& [k, v] = d2->elements[_i];
                res->set(k, v);
            }
            return Value(res);
        }
        
        if (lhs.isObjType(ObjType::SYM_MATRIX) || rhs.isObjType(ObjType::SYM_MATRIX)) {
            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX) || lhs.isObjType(ObjType::SYM_MATRIX);
            bool rhsIsMat = rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX) || rhs.isObjType(ObjType::SYM_MATRIX);
            if (lhsIsMat && rhsIsMat) return Value(lhs.asSymMatrix() + rhs.asSymMatrix());
            
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex() || lhs.isSymbolic();
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex() || rhs.isSymbolic();
            
            if (lhsIsMat && rhsIsScalar) return Value(lhs.asSymMatrix() + rhs.asSymbolic());
            if (lhsIsScalar && rhsIsMat) return Value(lhs.asSymbolic() + rhs.asSymMatrix());
        }

        if (lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(lhs.asObj())->mat + static_cast<ObjRealMatrix*>(rhs.asObj())->mat);
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(lhs.asObj())->mat + static_cast<ObjComplexMatrix*>(rhs.asObj())->mat);
            if (lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(lhs.asComplexMatrix() + rhs.asComplexMatrix());
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX)) return Value(lhs.asComplexMatrix() + rhs.asComplexMatrix());
            
            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool rhsIsMat = rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex();
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex();

            if (lhsIsMat && rhsIsScalar) {
                if (lhs.isObjType(ObjType::REAL_MATRIX) && !rhs.isComplex()) {
                    RealMatrix m = static_cast<ObjRealMatrix*>(lhs.asObj())->mat;
                    if (m.getRows() != m.getCols()) errMatScalarAddSquare();
                    double c = rhs.asFloat();
                    for (int i = 0; i < m.getRows(); ++i) m(i, i) += c;
                    return Value(m);
                }
                ComplexMatrix m = lhs.asComplexMatrix();
                if (m.getRows() != m.getCols()) errMatScalarAddSquare();
                Complex c = rhs.asComplex();
                for (int i = 0; i < m.getRows(); ++i) m(i, i) = m(i, i) + c;
                return Value(m);
            }
            if (lhsIsScalar && rhsIsMat) {
                if (rhs.isObjType(ObjType::REAL_MATRIX) && !lhs.isComplex()) {
                    RealMatrix m = static_cast<ObjRealMatrix*>(rhs.asObj())->mat;
                    if (m.getRows() != m.getCols()) errMatScalarAddSquare();
                    double c = lhs.asFloat();
                    for (int i = 0; i < m.getRows(); ++i) m(i, i) += c;
                    return Value(m);
                }
                ComplexMatrix m = rhs.asComplexMatrix();
                if (m.getRows() != m.getCols()) errMatScalarAddSquare();
                Complex c = lhs.asComplex();
                for (int i = 0; i < m.getRows(); ++i) m(i, i) = m(i, i) + c;
                return Value(m);
            }
            

            if (lhs.isSymbolic() || rhs.isSymbolic()) return Value(lhs.asSymbolic() + rhs.asSymbolic());


            if (lhs.isObjType(ObjType::COMPLEX) || rhs.isObjType(ObjType::COMPLEX)) return Value(lhs.asComplex() + rhs.asComplex());
            
            bool lhsIsExactInt = lhs.isBigInt() || lhs.isInt32();
            bool rhsIsExactInt = rhs.isBigInt() || rhs.isInt32();
            if (lhsIsExactInt && rhsIsExactInt) return Value(lhs.asBigInt() + rhs.asBigInt());
            if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac + static_cast<ObjFraction*>(rhs.asObj())->frac);
            if (lhs.isObjType(ObjType::FRACTION) && rhsIsExactInt) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac + Fraction(rhs.asBigInt()));
            if (lhsIsExactInt && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(Fraction(lhs.asBigInt()) + static_cast<ObjFraction*>(rhs.asObj())->frac);
            
            if (lhs.isFloat() || rhs.isFloat()) return Value(lhs.asFloat() + rhs.asFloat());
        
        JC2_THROW(TypeError, "Cannot add '" + lhs.typeName() + "' and '" + rhs.typeName() + "'.");
    }

    inline Value operator-(const Value& lhs, const Value& rhs) {
        bool lIsInt = lhs.isInt32() || lhs.isBool();
        bool rIsInt = rhs.isInt32() || rhs.isBool();
        if (lIsInt && rIsInt) {
            int32_t a = lhs.isInt32() ? lhs.asInt32() : (lhs.asBool() ? 1 : 0);
            int32_t b = rhs.isInt32() ? rhs.asInt32() : (rhs.asBool() ? 1 : 0);
            int64_t diff = static_cast<int64_t>(a) - b;
            if (diff >= -2147483648LL && diff <= 2147483647LL) return Value::fromInt32(static_cast<int32_t>(diff));
            return Value(BigInt(diff));
        }
        if (lhs.isNumber() && rhs.isNumber()) return Value(lhs.asNumber() - rhs.asNumber());
        
        if (lhs.isObjType(ObjType::DICT)) {
            if (rhs.isObjType(ObjType::SET) || rhs.isObjType(ObjType::LIST) || rhs.isObjType(ObjType::DICT)) {
                ObjDict* d1 = static_cast<ObjDict*>(lhs.asObj());
                ObjDict* res = GcHeap::get().allocate<ObjDict>();
                
                if (rhs.isObjType(ObjType::SET)) {
                    ObjSet* s2 = static_cast<ObjSet*>(rhs.asObj());
                    for (size_t _i = 0; _i < d1->elements.size(); ++_i) { if (!d1->isAlive(_i)) continue; const auto& [k, v] = d1->elements[_i];
                        if (s2->keys.find(k) == s2->keys.end()) res->set(k, v);
                    }
                } else if (rhs.isObjType(ObjType::LIST)) {
                    ObjList* l2 = static_cast<ObjList*>(rhs.asObj());
                    std::unordered_set<Value, ValueHasher, ValueEqual> toRemove;
                    for (const auto& k : l2->vec) toRemove.insert(k);
                    for (size_t _i = 0; _i < d1->elements.size(); ++_i) { if (!d1->isAlive(_i)) continue; const auto& [k, v] = d1->elements[_i];
                        if (toRemove.find(k) == toRemove.end()) res->set(k, v);
                    }
                } else if (rhs.isObjType(ObjType::DICT)) {
                    ObjDict* d2 = static_cast<ObjDict*>(rhs.asObj());
                    for (size_t _i = 0; _i < d1->elements.size(); ++_i) { if (!d1->isAlive(_i)) continue; const auto& [k, v] = d1->elements[_i];
                        if (d2->keyMap.find(k) == d2->keyMap.end()) res->set(k, v);
                    }
                }
                return Value(res);
            }
            JC2_THROW(TypeError, "Dict subtraction requires a Set, List, or Dict on the right side.");
        }

        if (lhs.isObjType(ObjType::SYM_MATRIX) || rhs.isObjType(ObjType::SYM_MATRIX)) {
            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX) || lhs.isObjType(ObjType::SYM_MATRIX);
            bool rhsIsMat = rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX) || rhs.isObjType(ObjType::SYM_MATRIX);
            if (lhsIsMat && rhsIsMat) return Value(lhs.asSymMatrix() - rhs.asSymMatrix());
            
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex() || lhs.isSymbolic();
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex() || rhs.isSymbolic();
            
            if (lhsIsMat && rhsIsScalar) return Value(lhs.asSymMatrix() - rhs.asSymbolic());
            if (lhsIsScalar && rhsIsMat) return Value(lhs.asSymbolic() - rhs.asSymMatrix());
        }

        if (lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX)) return Value(static_cast<ObjRealMatrix*>(lhs.asObj())->mat - static_cast<ObjRealMatrix*>(rhs.asObj())->mat);
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(static_cast<ObjComplexMatrix*>(lhs.asObj())->mat - static_cast<ObjComplexMatrix*>(rhs.asObj())->mat);
            if (lhs.isObjType(ObjType::REAL_MATRIX) && rhs.isObjType(ObjType::COMPLEX_MATRIX)) return Value(lhs.asComplexMatrix() - rhs.asComplexMatrix());
            if (lhs.isObjType(ObjType::COMPLEX_MATRIX) && rhs.isObjType(ObjType::REAL_MATRIX)) return Value(lhs.asComplexMatrix() - rhs.asComplexMatrix());
            
            bool lhsIsMat = lhs.isObjType(ObjType::REAL_MATRIX) || lhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool rhsIsMat = rhs.isObjType(ObjType::REAL_MATRIX) || rhs.isObjType(ObjType::COMPLEX_MATRIX);
            bool lhsIsScalar = lhs.isNumber() || lhs.isBigInt() || lhs.isObjType(ObjType::FRACTION) || lhs.isComplex();
            bool rhsIsScalar = rhs.isNumber() || rhs.isBigInt() || rhs.isObjType(ObjType::FRACTION) || rhs.isComplex();

            if (lhsIsMat && rhsIsScalar) {
                if (lhs.isObjType(ObjType::REAL_MATRIX) && !rhs.isComplex()) {
                    RealMatrix m = static_cast<ObjRealMatrix*>(lhs.asObj())->mat;
                    if (m.getRows() != m.getCols()) errMatScalarSubSquare();
                    double c = rhs.asFloat();
                    for (int i = 0; i < m.getRows(); ++i) m(i, i) -= c;
                    return Value(m);
                }
                ComplexMatrix m = lhs.asComplexMatrix();
                if (m.getRows() != m.getCols()) errMatScalarSubSquare();
                Complex c = rhs.asComplex();
                for (int i = 0; i < m.getRows(); ++i) m(i, i) = m(i, i) - c;
                return Value(m);
            }
            if (lhsIsScalar && rhsIsMat) {
                if (rhs.isObjType(ObjType::REAL_MATRIX) && !lhs.isComplex()) {
                    RealMatrix m = static_cast<ObjRealMatrix*>(rhs.asObj())->mat;
                    if (m.getRows() != m.getCols()) errMatScalarSubSquare();
                    double c = lhs.asFloat();
                    RealMatrix res(m.getRows(), m.getCols());
                    for (int i = 0; i < m.getRows(); ++i) {
                        for (int j = 0; j < m.getCols(); ++j) {
                            res(i, j) = (i == j ? c : 0.0) - m(i, j);
                        }
                    }
                    return Value(res);
                }
                ComplexMatrix m = rhs.asComplexMatrix();
                if (m.getRows() != m.getCols()) errMatScalarSubSquare();
                Complex c = lhs.asComplex();
                ComplexMatrix res(m.getRows(), m.getCols());
                for (int i = 0; i < m.getRows(); ++i) {
                    for (int j = 0; j < m.getCols(); ++j) {
                        res(i, j) = (i == j ? c : Complex(0.0, 0.0)) - m(i, j);
                    }
                }
                return Value(res);
            }
            
            if (lhs.isObjType(ObjType::SET) && rhs.isObjType(ObjType::SET)) {
                ObjSet* s1 = static_cast<ObjSet*>(lhs.asObj());
                ObjSet* s2 = static_cast<ObjSet*>(rhs.asObj());
                ObjSet* res = GcHeap::get().allocate<ObjSet>();
                for (size_t _i = 0; _i < s1->elements.size(); ++_i) { if (!s1->isAlive(_i)) continue; const auto& val = s1->elements[_i];
                    if (s2->keys.find(val) == s2->keys.end()) {
                        res->add(val);
                    }
                }
                return Value(res);
            }

            if (lhs.isSymbolic() || rhs.isSymbolic()) return Value(lhs.asSymbolic() - rhs.asSymbolic());


            if (lhs.isObjType(ObjType::COMPLEX) || rhs.isObjType(ObjType::COMPLEX)) return Value(lhs.asComplex() - rhs.asComplex());
            
            bool lhsIsExactInt = lhs.isBigInt() || lhs.isInt32();
            bool rhsIsExactInt = rhs.isBigInt() || rhs.isInt32();
            if (lhsIsExactInt && rhsIsExactInt) return Value(lhs.asBigInt() - rhs.asBigInt());
            if (lhs.isObjType(ObjType::FRACTION) && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac - static_cast<ObjFraction*>(rhs.asObj())->frac);
            if (lhs.isObjType(ObjType::FRACTION) && rhsIsExactInt) return Value::fromFraction(static_cast<ObjFraction*>(lhs.asObj())->frac - Fraction(rhs.asBigInt()));
            if (lhsIsExactInt && rhs.isObjType(ObjType::FRACTION)) return Value::fromFraction(Fraction(lhs.asBigInt()) - static_cast<ObjFraction*>(rhs.asObj())->frac);
            
            if (lhs.isFloat() || rhs.isFloat()) return Value(lhs.asFloat() - rhs.asFloat());
        
        JC2_THROW(TypeError, "Cannot subtract '" + rhs.typeName() + "' from '" + lhs.typeName() + "'.");
    }

inline ObjClosure* Value::asFunction() const {
    if (isObjType(ObjType::CLOSURE)) return static_cast<ObjClosure*>(asObj());
    JC2_THROW(TypeError, "Expected a function.");
}

// 打印保护：顶层容器最多展示的元素数量，超出截断为 "..."（防刷屏）
inline constexpr size_t kMaxPrintElements = 50;

// 核心打印：full=false 可读（截断、矩阵 2D、字符串裸、instance __str__），full=true 精确（完整、矩阵 1D、字符串带引号、instance __repr__）
inline void printValue(std::ostream& os, const Value& val, bool full, std::vector<const void*>& visited,
                       bool nested = false) {
    auto printNested = [&os, &visited, full](const Value& v) {
        if (v.isNone()) os << "none";
        else if (v.isUninit()) os << "<uninit>";
        else printValue(os, v, full, visited, true);  // ★ 共享 visited，容器内元素沿用当前 full；nested 保留引号/循环检测
    };

    if (val.isNone()) { os << "none"; return; }
    if (val.isUninit()) { os << "<uninit>"; return; }
    if (val.isBool()) { os << (val.asBool() ? "true" : "false"); return; }
    if (val.isInt32()) { os << val.asInt32(); return; }
    if (val.isFloat()) {
        double v = val.asFloatRaw();
        std::ostringstream temp;
        temp << v;
        std::string s = temp.str();
        if (std::isfinite(v) && s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
            s += ".0";
        }
        os << s;
        return;
    }

    Obj* obj = val.asObj();
    switch (obj->type) {
        case ObjType::STRING:
            if (full || nested) os << "\"" << static_cast<ObjString*>(obj)->str << "\"";
            else os << static_cast<ObjString*>(obj)->str;
            break;
        case ObjType::BIGINT: os << static_cast<ObjBigInt*>(obj)->num; break;
        case ObjType::FRACTION: os << static_cast<ObjFraction*>(obj)->frac; break;
        case ObjType::COMPLEX: os << static_cast<ObjComplex*>(obj)->comp; break;
        case ObjType::REAL_MATRIX: {
            const auto& m = static_cast<ObjRealMatrix*>(obj)->mat;
            if (m.getRows() * m.getCols() == 0) os << "[]";
            else printMatrix(os, m, full);
            break;
        }
        case ObjType::COMPLEX_MATRIX: {
            const auto& m = static_cast<ObjComplexMatrix*>(obj)->mat;
            if (m.getRows() * m.getCols() == 0) os << "[]";
            else printMatrix(os, m, full);
            break;
        }
        case ObjType::SYM_MATRIX: {
            const auto& m = static_cast<ObjSymMatrix*>(obj)->mat;
            if (m.getRows() * m.getCols() == 0) os << "[]";
            else printSymMatrix(os, m, full);
            break;
        }
        case ObjType::SYMBOLIC: os << static_cast<ObjSym*>(obj)->sym.toString(); break;
        case ObjType::CLOSURE: os << static_cast<ObjClosure*>(obj)->toString(); break;
        case ObjType::CLASS: {
            std::string n = static_cast<ObjClass*>(obj)->name;
            if (n.empty()) os << "<anonymous class>";
            else os << "<class " << n << ">";
            break;
        }
        case ObjType::SUPER_PROXY: os << "<super>"; break;
        case ObjType::NAMESPACE: {
            std::string n = static_cast<ObjNamespace*>(obj)->name;
            if (n.empty()) os << "<anonymous namespace>";
            else os << "<namespace " << n << ">";
            break;
        }
        case ObjType::UPVALUE: os << "<upvalue>"; break;
        case ObjType::TYPE_DEF: os << "<type '" << static_cast<ObjTypeDef*>(obj)->name() << "'>"; break;
        case ObjType::SLICE: {
            auto slice = static_cast<ObjSlice*>(obj);
            auto printArg = [&os](int v) { if (v == ObjSlice::SLICE_NONE) os << "none"; else os << v; };
            os << "slice(";
            printArg(slice->start); os << ", ";
            printArg(slice->end); os << ", ";
            printArg(slice->step); os << ")";
            break;
        }
        case ObjType::LIST: {
            ObjList* list = static_cast<ObjList*>(obj);
            RecursionGuard guard(visited, list);
            if (guard.isCycle) { os << "@[...]"; break; }
            os << "@[";
            size_t shown = 0;
            for (size_t i = 0; i < list->vec.size(); ++i) {
                if (!full && shown == kMaxPrintElements) { os << ", ..."; break; }
                if (shown > 0) os << ", ";
                try { printNested(list->vec[i]); } catch (...) { os << "?"; }
                ++shown;
            }
            os << "]";
            break;
        }
        case ObjType::DICT: {
            ObjDict* dict = static_cast<ObjDict*>(obj);
            RecursionGuard guard(visited, dict);
            if (guard.isCycle) { os << "%{...}"; break; }
            os << "%{";
            size_t shown = 0;
            for (size_t i = 0; i < dict->elements.size(); ++i) {
                if (!dict->isAlive(i)) continue;
                if (!full && shown == kMaxPrintElements) { os << ", ..."; break; }
                if (shown > 0) os << ", ";
                try { printNested(dict->elements[i].first); } catch (...) { os << "?"; }
                os << ": ";
                try { printNested(dict->elements[i].second); } catch (...) { os << "?"; }
                ++shown;
            }
            os << "}";
            break;
        }
        case ObjType::SET: {
            ObjSet* set = static_cast<ObjSet*>(obj);
            RecursionGuard guard(visited, set);
            if (guard.isCycle) { os << "@{...}"; break; }
            os << "@{";
            size_t shown = 0;
            for (size_t i = 0; i < set->elements.size(); ++i) {
                if (!set->isAlive(i)) continue;
                if (!full && shown == kMaxPrintElements) { os << ", ..."; break; }
                if (shown > 0) os << ", ";
                try { printNested(set->elements[i]); } catch (...) { os << "?"; }
                ++shown;
            }
            os << "}";
            break;
        }
        case ObjType::INSTANCE: {
            ObjInstance* inst = static_cast<ObjInstance*>(obj);
            RecursionGuard guard(visited, inst);
            std::string cname = inst->classDef ? inst->classDef->name : "unknown";
            std::string prefix = cname.empty() ? "anonymous class" : cname;
            if (guard.isCycle) { os << "<" << prefix << " {...}>"; break; }
                
            try {
                if (full || nested) {
                    auto [foundRepl, replRes] = invokeDunder(inst, "__repr__");
                    if (foundRepl) {
                        if (replRes.isString()) os << replRes.asString();
                        else printValue(os, replRes, full, visited, true);
                        break;
                    }
                    auto [foundStr, strRes] = invokeDunder(inst, "__str__");
                    if (foundStr) {
                        if (strRes.isString()) os << strRes.asString();
                        else printValue(os, strRes, full, visited, true);
                        break;
                    }
                } else {
                    auto [foundStr, strRes] = invokeDunder(inst, "__str__");
                    if (foundStr) {
                        if (strRes.isString()) os << strRes.asString();
                        else printValue(os, strRes, full, visited, true);
                        break;
                    }
                    auto [foundRepl, replRes] = invokeDunder(inst, "__repr__");
                    if (foundRepl) {
                        if (replRes.isString()) os << replRes.asString();
                        else printValue(os, replRes, full, visited, true);
                        break;
                    }
                }
            } catch (...) {}

            os << "<" << prefix << " {";
                bool first = true;
                std::vector<std::pair<std::string, PropertyDescriptor>> shownProps;
                inst->ownForEach([&](const std::string& k, const PropertyDescriptor& p) {
                    if (p.is_local || isReservedInternalName(k)) return;
                    shownProps.emplace_back(k, p);
                });
                std::sort(shownProps.begin(), shownProps.end(),
                          [](const auto& a, const auto& b) { return a.first < b.first; });
                for (const auto& [k, prop] : shownProps) {
                    if (!first) os << ", ";
                    if (prop.is_const) os << "const ";
                    
                    os << k << ": ";
                    try { printNested(prop.val); } catch (...) { os << "?"; }
                    first = false;
                }
                os << "}>";
            break;
        }
        case ObjType::TASK: os << static_cast<ObjTask*>(obj)->describe(); break;
        default: os << "<object>"; break;
    }
}

inline std::string Value::toString() const {
    std::ostringstream oss;
    std::vector<const void*> visited;
    printValue(oss, *this, false, visited);
    return oss.str();
}

inline std::string Value::toRepr() const {
    std::ostringstream oss;
    std::vector<const void*> visited;
    printValue(oss, *this, true, visited);
    return oss.str();
}

inline std::ostream& operator<<(std::ostream& os, const Value& val) {
    os << val.toString();
    return os;
}

// ★ 精确数值的统一哈希：原生数值分支与符号数值节点（SymNum）共用。
//   不变量：相等 ⇒ 等哈希。Value::equals 允许 `cas.diff(x,x) == 1`（跨类型相等），
//   所以符号 1 必须与 int32 1 / BigInt 1 / Fraction 1 哈希一致，否则 dict/set
//   混用时会查不到。规则与原生 CASVal 分支逐字一致（含 Fraction 的
//   "可被 double 精确表示就走 double"通道）。缓存由原生分支各自负责，此处不缓存。
inline size_t hashCASValForValue(const CASVal& cv) {
    if (std::holds_alternative<int32_t>(cv)) return sipHash24Double(static_cast<double>(std::get<int32_t>(cv)));
    if (std::holds_alternative<double>(cv)) {
        double d = std::get<double>(cv);
        if (d == 0.0) d = 0.0;
        return sipHash24Double(d);
    }
    if (std::holds_alternative<BigInt>(cv)) {
        const BigInt& bi = std::get<BigInt>(cv);
        try {
            int64_t i64 = bi.toInt64();
            if (i64 >= -9007199254740992LL && i64 <= 9007199254740992LL) {
                double d = static_cast<double>(i64);
                if (d == 0.0) d = 0.0;
                return sipHash24Double(d);
            }
        } catch (...) {}
        const auto& raw = bi.getRawData();
        size_t h = sipHash24(raw.data(), raw.size() * sizeof(uint32_t));
        if (bi.getSign()) h ^= 0xAAAAAAAAAAAAAAAAULL;
        return h ^ 0xCF1A5E7B3D9204F6ULL;
    }
    const Fraction& fr = std::get<Fraction>(cv);
    if (fr.getDenRef() == BigInt(1)) return hashCASValForValue(CASVal(fr.getNumRef()));
    try {
        double d = fr.toFloat();
        if (std::isfinite(d)) {
            if (Fraction::fromFloat(d == 0.0 ? 0.0 : d) == fr) {
                if (d == 0.0) d = 0.0;
                return sipHash24Double(d);
            }
        }
    } catch (...) {}
    const auto& numRaw = fr.getNumRef().getRawData();
    const auto& denRaw = fr.getDenRef().getRawData();
    size_t h1 = sipHash24(numRaw.data(), numRaw.size() * sizeof(uint32_t));
    if (fr.getNumRef().getSign()) h1 ^= 0xAAAAAAAAAAAAAAAAULL;
    size_t h2 = sipHash24(denRaw.data(), denRaw.size() * sizeof(uint32_t));
    if (fr.getDenRef().getSign()) h2 ^= 0xAAAAAAAAAAAAAAAAULL;
    return h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2)) ^ 0xA38F6D2E1B7C54E0ULL;
}

inline size_t ValueHasher::operator()(const Value& v) const {
    // 统一将 int32, double, bool 转换为 double 进行哈希，确保 1 == 1.0 == true 时哈希值绝对一致
    if (v.isInt32()) return sipHash24Double(static_cast<double>(v.asInt32()));
    if (v.isFloat()) {
        double d = v.asFloatRaw();
        if (d == 0.0) d = 0.0; // 归一化 -0.0
        return sipHash24Double(d);
    }
    if (v.isBool()) return sipHash24Double(v.asBool() ? 1.0 : 0.0);
    if (v.isNone()) {
        const uint64_t tag = 0x4E4F4E4500000001ULL;
        return sipHash24(&tag, sizeof(tag));
    }
    if (v.isUninit()) {
        const uint64_t tag = 0x554E494E49540002ULL;
        return sipHash24(&tag, sizeof(tag));
    }
    
    Obj* obj = v.asObj();
    switch (obj->type) {
        case ObjType::STRING: return static_cast<ObjString*>(obj)->hash; // ★ O(1) 哈希
        case ObjType::BIGINT: {
            auto objBigInt = static_cast<ObjBigInt*>(obj);
            if (objBigInt->has_cached_hash) return objBigInt->cached_hash;
            const BigInt& bi = objBigInt->num;
            size_t h = 0;
            try {
                int64_t i64 = bi.toInt64();
                if (i64 >= -9007199254740992LL && i64 <= 9007199254740992LL) {
                    double d = static_cast<double>(i64);
                    if (d == 0.0) d = 0.0;
                    h = sipHash24Double(d);
                    objBigInt->cached_hash = h;
                    objBigInt->has_cached_hash = true;
                    return h;
                }
            } catch (...) {}
            const auto& raw = bi.getRawData();
            h = sipHash24(raw.data(), raw.size() * sizeof(uint32_t));
            if (bi.getSign()) h ^= 0xAAAAAAAAAAAAAAAAULL;
            h ^= 0xCF1A5E7B3D9204F6ULL;
            objBigInt->cached_hash = h;
            objBigInt->has_cached_hash = true;
            return h;
        }
        case ObjType::FRACTION: {
            auto objFrac = static_cast<ObjFraction*>(obj);
            if (objFrac->has_cached_hash) return objFrac->cached_hash;
            const Fraction& fr = objFrac->frac;
            size_t h = 0;
            if (fr.getDenRef() == BigInt(1)) {
                h = ValueHasher{}(Value(fr.getNumRef()));
                objFrac->cached_hash = h;
                objFrac->has_cached_hash = true;
                return h;
            }
            try {
                double d = fr.toFloat();
                if (std::isfinite(d)) {
                    if (Fraction::fromFloat(d == 0.0 ? 0.0 : d) == fr) {
                        if (d == 0.0) d = 0.0;
                        h = sipHash24Double(d);
                        objFrac->cached_hash = h;
                        objFrac->has_cached_hash = true;
                        return h;
                    }
                }
            } catch (...) {}
            const auto& numRaw = fr.getNumRef().getRawData();
            const auto& denRaw = fr.getDenRef().getRawData();
            size_t h1 = sipHash24(numRaw.data(), numRaw.size() * sizeof(uint32_t));
            if (fr.getNumRef().getSign()) h1 ^= 0xAAAAAAAAAAAAAAAAULL;
            size_t h2 = sipHash24(denRaw.data(), denRaw.size() * sizeof(uint32_t));
            if (fr.getDenRef().getSign()) h2 ^= 0xAAAAAAAAAAAAAAAAULL;
            h = h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2)) ^ 0xA38F6D2E1B7C54E0ULL;
            objFrac->cached_hash = h;
            objFrac->has_cached_hash = true;
            return h;
        }
        case ObjType::COMPLEX: {
            auto c = static_cast<ObjComplex*>(obj)->comp;
            double r = c.real; if (r == 0.0) r = 0.0;
            if (c.imag == 0.0) return sipHash24Double(r);
            double i = c.imag; if (i == 0.0) i = 0.0;
            return sipHash24Double(r) ^ (sipHash24Double(i) << 1);
        }
        case ObjType::REAL_MATRIX: {
            auto om = static_cast<ObjRealMatrix*>(obj);
            if (om->has_cached_hash) return om->cached_hash;
            auto raw = om->mat.rawData();
            size_t sz = raw.size();
            size_t seed = sipHash24(&sz, sizeof(size_t)) ^ kMatrixHashSeed;
            for (size_t idx = 0; idx < raw.size(); ++idx) {
                double d = raw[idx]; if (d == 0.0) d = 0.0;
                size_t h = sipHash24Double(d) + 0x9e3779b9 + idx;
                seed ^= h + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            }
            om->cached_hash = seed;
            om->has_cached_hash = true;
            return seed;
        }
        case ObjType::COMPLEX_MATRIX: {
            auto om = static_cast<ObjComplexMatrix*>(obj);
            if (om->has_cached_hash) return om->cached_hash;
            auto raw = om->mat.rawData();
            size_t sz = raw.size();
            size_t seed = sipHash24(&sz, sizeof(size_t)) ^ kMatrixHashSeed;
            for (size_t idx = 0; idx < raw.size(); ++idx) {
                double r = raw[idx].real; if (r == 0.0) r = 0.0;
                double i = raw[idx].imag; if (i == 0.0) i = 0.0;
                size_t h = (i == 0.0) ? sipHash24Double(r) : (sipHash24Double(r) ^ (sipHash24Double(i) << 1));
                h += 0x9e3779b9 + idx;
                seed ^= h + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            }
            om->cached_hash = seed;
            om->has_cached_hash = true;
            return seed;
        }
        case ObjType::SYM_MATRIX: {
            auto om = static_cast<ObjSymMatrix*>(obj);
            if (om->has_cached_hash) return om->cached_hash;
            auto raw = om->mat.rawData();
            size_t sz = raw.size();
            size_t seed = sipHash24(&sz, sizeof(size_t)) ^ kMatrixHashSeed;
            for (size_t idx = 0; idx < raw.size(); ++idx) {
                // 符号元素按数值哈希（与标量 SYMBOLIC 分支同规则），不能按 toString()——
                // 否则符号矩阵与等值的实数矩阵哈希不同，破坏"相等 ⇒ 等哈希"。
                const SymExpr& se = raw[idx];
                size_t h = (se.ptr && se.ptr->getType() == SymType::NUM)
                    ? hashCASValForValue(static_cast<SymNum*>(se.ptr)->value)
                    : static_cast<size_t>(symbolicHash(se));
                h += 0x9e3779b9 + idx;
                seed ^= h + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            }
            om->cached_hash = seed;
            om->has_cached_hash = true;
            return seed;
        }
        // ★ 符号数值节点（SymNum）必须与它所表示的原生数值同哈希。
        //   Value::equals 已经让 `cas.diff(x,x) == 1` 成立（跨类型相等），若这里
        //   按 toString() 哈希，就会出现"相等但不等哈希"——dict/set 混用符号值与
        //   原生值时会查不到（实测 {cas.diff(x,x): "v"}[cas.diff(x,x)] 报
        //   Key '1' not found）。转交给原生值走上面那套统一规则即可。
        case ObjType::SYMBOLIC: {
            const SymExpr& se = static_cast<ObjSym*>(obj)->sym;
            if (se.ptr && se.ptr->getType() == SymType::NUM) {
                return hashCASValForValue(static_cast<SymNum*>(se.ptr)->value);
            }
            return static_cast<size_t>(symbolicHash(se));
        }
        case ObjType::TYPE_DEF: { const void* p = obj; return static_cast<size_t>(sipHash24(&p, sizeof(p))); }
        case ObjType::SLICE: {
            auto slice = static_cast<ObjSlice*>(obj);
            size_t h1 = sipHash24Double(static_cast<double>(slice->start));
            size_t h2 = sipHash24Double(static_cast<double>(slice->end));
            size_t h3 = sipHash24Double(static_cast<double>(slice->step));
            size_t h = h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2));
            return h ^ (h3 + 0x9e3779b9 + (h << 6) + (h >> 2));
        }
        case ObjType::LIST: {
            auto l = static_cast<ObjList*>(obj);
            if (!l->is_frozen) errUnhashable();
            if (l->has_cached_hash) return l->cached_hash;
            size_t sz = l->vec.size();
            size_t seed = sipHash24(&sz, sizeof(size_t)) ^ 0x6F2D8A4E1C5B7093ULL;
            for (size_t idx = 0; idx < l->vec.size(); ++idx) {
                size_t h = ValueHasher{}(l->vec[idx]) + 0x9e3779b9 + idx;
                seed ^= h + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            }
            l->cached_hash = seed; l->has_cached_hash = true;
            return seed;
        }
        case ObjType::DICT: {
            auto d = static_cast<ObjDict*>(obj);
            if (!d->is_frozen) errUnhashable();
            if (d->has_cached_hash) return d->cached_hash;
            size_t sz = d->liveSize();
            size_t seed = sipHash24(&sz, sizeof(size_t)) ^ 0x3B8E7A1F5D2C6049ULL;
            for (size_t _i = 0; _i < d->elements.size(); ++_i) { if (!d->isAlive(_i)) continue; const auto& [k, val] = d->elements[_i];
                size_t k_hash = ValueHasher{}(k);
                size_t v_hash = ValueHasher{}(val);
                size_t kv_hash = k_hash ^ (v_hash + 0x9e3779b9 + (k_hash << 6) + (k_hash >> 2));
                kv_hash *= 0xBF58476D1CE4E5B9ULL;
                kv_hash ^= kv_hash >> 31;
                kv_hash *= 0x94D049BB133111EBULL;
                seed += kv_hash;
            }
            d->cached_hash = seed; d->has_cached_hash = true;
            return seed;
        }
        case ObjType::SET: {
            auto s = static_cast<ObjSet*>(obj);
            if (!s->is_frozen) errUnhashable();
            if (s->has_cached_hash) return s->cached_hash;
            size_t sz = s->liveSize();
            size_t seed = sipHash24(&sz, sizeof(size_t)) ^ 0x5C9D2E4F1A8B7063ULL;
            for (size_t _i = 0; _i < s->elements.size(); ++_i) { if (!s->isAlive(_i)) continue; const auto& e = s->elements[_i];
                size_t h = ValueHasher{}(e);
                h *= 0xBF58476D1CE4E5B9ULL;
                h ^= h >> 31;
                h *= 0x94D049BB133111EBULL;
                seed += h;
            }
            s->cached_hash = seed; s->has_cached_hash = true;
            return seed;
        }
        case ObjType::SUPER_PROXY: {
            auto sp = static_cast<ObjSuper*>(obj);
            size_t h1 = sipHash24(&sp->instance, sizeof(void*));
            size_t h2 = sipHash24(&sp->parentClass, sizeof(void*));
            return h1 ^ (h2 + 0x9e3779b9 + (h1 << 6) + (h1 >> 2));
        }
        case ObjType::INSTANCE: {
            auto inst = static_cast<ObjInstance*>(obj);
            auto [found, res] = invokeDunder(inst, "__hash__");
            if (found) {
                if (res.isNumber()) return sipHash24Double(res.asFloat());
                if (res.isString()) return sipHash24String(res.asString());
                // ★ BigInt 必须复用顶层那个哈希器，而不是另开一条字符串路径。
                //   顶层对能塞进 ±2^53 的 BigInt 走 sipHash24Double，这里却一律
                //   sipHash24String(十进制)，于是 hash(obj) != hash(obj.__hash__())：
                //     __hash__() = hash(1001) 时，hash(obj) 走字符串、hash(1001) 走
                //     双精度，两者不等（实测 hash(str(r)) == hash(obj) 才是 true）。
                //   这是同一个哈希器内部的自我不一致，转交给它按类型自行分流即可。
                if (res.isBigInt()) return ValueHasher{}(res);
            }
            if (inst->is_frozen) {
                if (inst->has_cached_hash) return inst->cached_hash;
                std::string cname = inst->classDef ? inst->classDef->name : "";
                size_t seed = sipHash24String(cname);
                size_t sz = inst->ownSize() + inst->privateSize();
                size_t fields_hash = sipHash24(&sz, sizeof(size_t)) ^ 0xE7B2A4D8F1C56039ULL;
                inst->ownForEach([&](const std::string& k, const PropertyDescriptor& prop) {
                    size_t k_hash = sipHash24String(k);
                    size_t v_hash = ValueHasher{}(prop.val);
                    size_t kv_hash = k_hash ^ (v_hash + 0x9e3779b9 + (k_hash << 6) + (k_hash >> 2));
                    kv_hash *= 0xBF58476D1CE4E5B9ULL;
                    kv_hash ^= kv_hash >> 31;
                    kv_hash *= 0x94D049BB133111EBULL;
                    fields_hash += kv_hash;
                });
                // ★ 私有属性同样计入哈希（键 = 声明类 + 纯名字），与判等口径一致
                inst->forEachPrivate([&](const ObjClass* owner, const std::string& k, const PropertyDescriptor& prop) {
                    size_t k_hash = sipHash24String(k) ^ static_cast<size_t>(reinterpret_cast<uintptr_t>(owner));
                    size_t v_hash = ValueHasher{}(prop.val);
                    size_t kv_hash = k_hash ^ (v_hash + 0x9e3779b9 + (k_hash << 6) + (k_hash >> 2));
                    kv_hash *= 0xBF58476D1CE4E5B9ULL;
                    kv_hash ^= kv_hash >> 31;
                    kv_hash *= 0x94D049BB133111EBULL;
                    fields_hash += kv_hash;
                });
                seed ^= fields_hash + 0x9e3779b9 + (seed << 6) + (seed >> 2);
                inst->cached_hash = seed;
                inst->has_cached_hash = true;
                return seed;
            }
            errUnhashable();
        }
        default: return sipHash24(&obj, sizeof(void*));
    }
}

inline bool ValueEqual::operator()(const Value& lhs, const Value& rhs) const {
    return Value::equals(lhs, rhs);
}

inline void GcHeap::markObj(Obj* obj) {
    if (!obj || obj->isMarked) return;
    obj->isMarked = true;
    
    switch (obj->type) {
        case ObjType::LIST: {
            for (auto& v : static_cast<ObjList*>(obj)->vec) markValue(v);
            break;
        }
        case ObjType::DICT: {
            for (auto& [k, v] : static_cast<ObjDict*>(obj)->elements) {
                markValue(k); markValue(v);
            }
            break;
        }
        case ObjType::SET: {
            for (auto& v : static_cast<ObjSet*>(obj)->elements) markValue(v);
            break;
        }
        case ObjType::CLOSURE: {
            auto closure = static_cast<ObjClosure*>(obj);
            markObj(closure->owner_class);
            for (auto& v : closure->defaultValues) markValue(v);
            for (int i = 0; i < closure->upvalueCount; ++i) {
                markObj(closure->upvalues[i]);
            }
            if (closure->paramTypes) {
                for (int i = 0; i < closure->paramTypesCount; ++i) {
                    markValue(closure->paramTypes[i]);
                }
            }
            markValue(closure->returnType);
            break;
        }
        case ObjType::CLASS: {
            auto cls = static_cast<ObjClass*>(obj);
            markObj(cls->parent);
            for (auto& [k, prop] : cls->properties) markValue(prop.val);
            // ★ 实例成员模板表必须一起走：方法闭包（含 init）唯一的所有者就是这张表，
            //   不 mark 就会在类本身存活时把方法当垃圾回收掉 —— 类的 refCount 恒为 0，
            //   而 CLASS 属于"容器"，sweep 里不会用 refCount 兜底。
            for (auto& [k, prop] : cls->members) markValue(prop.val);
            // ★ 私有属性（方法模板 / static）同理由本类独占持有，必须一并 mark
            for (auto& [k, prop] : cls->privateMembers) markValue(prop.val);
            // ★ 生命周期钩子同理：构造器与字段初始化器只由类持有
            markValue(cls->initFn.val);
            markValue(cls->finalizeFn.val);
            markValue(cls->fieldInitFn.val);
            break;
        }
        case ObjType::INSTANCE: {
            auto inst = static_cast<ObjInstance*>(obj);
            markObj(inst->classDef);
            for (auto& [k, prop] : inst->properties) markValue(prop.val);
            // ★ 私有子表的【键是声明类指针】，也是 GC 引用：漏了 mark 会让类对象在
            //   实例仍存活时被回收（闸门 45：对象持有的 GC 引用必须落在显式边上）。
            for (auto& [owner, table] : inst->privateMembers) {
                markObj(const_cast<ObjClass*>(owner));
                for (auto& [name, prop] : table) markValue(prop.val);
            }
            if (inst->slots && inst->slotMode()) {
                const int total = static_cast<int>(inst->classDef->slotNames.size());
                for (int i = 0; i < total; ++i) {
                    // ★ 位图按**绝对槽位号**分字：前 SLOT_INLINE 个在 slotsOwned，
                    //   其余在 slotsOwnedBig[i / 64]（分配大小 (n+63)/64 同样按绝对值；
                    //   置位侧见 Value.h 的 slotsOwnedBig[idx / 64] |= 1ull << (idx % 64)）。
                    //   这里原来是 `slotsOwnedBig`（即第 0 个字）配 `i % 64` 判位，
                    //   于是 i >= SLOT_INLINE 的已赋值槽一律被判成"未赋值" →
                    //   该槽持有的对象不被 mark → 被 sweep 回收 → 之后实例析构或访问
                    //   该槽时就是 use-after-free（ASan 栈：~ObjInstance → ~Value → releaseObj）。
                    uint64_t word = 0;
                    if (i < ObjInstance::SLOT_INLINE) {
                        word = inst->slotsOwned;
                    } else if (inst->slotsOwnedBig) {
                        word = inst->slotsOwnedBig[i / 64];
                    }
                    if (!(word & (1ull << (i % 64)))) continue;
                    markValue(inst->slots[i]);
                }
            }
            break;
        }
        case ObjType::SUPER_PROXY: {
            auto sp = static_cast<ObjSuper*>(obj);
            markObj(sp->instance);
            markObj(sp->parentClass);
            break;
        }
        case ObjType::NAMESPACE: {
            auto ns = static_cast<ObjNamespace*>(obj);
            for (auto& [k, f] : ns->fields) markObj(f.upval);
            break;
        }
        case ObjType::UPVALUE: {
            auto uv = static_cast<ObjUpVal*>(obj);
            markValue(uv->closed);
            break;
        }
        case ObjType::TYPE_DEF: {
            auto td = static_cast<ObjTypeDef*>(obj);
            for (auto& t : td->types) {
                if (std::holds_alternative<ObjClass*>(t)) {
                    markObj(std::get<ObjClass*>(t));
                }
            }
            break;
        }
        case ObjType::SPREAD: {
            markValue(static_cast<ObjSpread*>(obj)->value);
            break;
        }
        default: break;
    }
    if (markExtraCallback) markExtraCallback(obj);
}

inline void GcHeap::markValue(const Value& val) {
    if (val.isObj()) markObj(val.asObj());
}

inline int GcHeap::collectGarbage() {
    if (gc_locked_) return 0;
    gc_locked_ = true;

    if (markCallback) markCallback();
        
    for (Obj* obj : tempObjRoots_) markObj(obj);
    for (Value* val : tempValueRoots_) {
        if (val) markValue(*val);
    }

    std::vector<Obj*> finalizerQueue;
    if (hasFinalizerCallback) {
        Obj* curr = objects_;
        while (curr) {
            if (!curr->isMarked && curr->type == ObjType::INSTANCE) {
                if (hasFinalizerCallback(curr)) {
                    finalizerQueue.push_back(curr);
                }
            }
            curr = curr->next;
        }
        for (Obj* obj : finalizerQueue) {
            markObj(obj);
        }
    }

    if (sweepCallback) sweepCallback();

    int freed = sweep();

    if (!finalizerQueue.empty() && executeFinalizerCallback) {
        for (Obj* obj : finalizerQueue) {
            executeFinalizerCallback(obj);
        }
    }

    gc_locked_ = false;
    return freed;
}

inline ObjString* internString(const std::string& str) {
    auto it = g_internedStrings.find(str);
    if (it != g_internedStrings.end()) {
        return it->second;
    }
    ObjString* obj = GcHeap::get().allocate<ObjString>(str);
    g_internedStrings[str] = obj;
    return obj;
}

// ★ 格式说明符（Python 对齐）：[[fill]align][sign][#][0][width][grouping][.precision][type]
// 供 f-string 运行时、常量折叠、format() 三处复用。
inline std::string applyFormatSpec(const Value& val, const std::string& spec) {
    size_t si = 0;
    auto isAlign = [](char c) { return c == '<' || c == '>' || c == '^' || c == '='; };

    char fill = ' ';
    char align = '\0';
    if (si + 1 < spec.size() && isAlign(spec[si + 1])) { fill = spec[si]; align = spec[si + 1]; si += 2; }
    else if (si < spec.size() && isAlign(spec[si])) { align = spec[si]; si++; }

    char sign = '\0';
    if (si < spec.size() && (spec[si] == '+' || spec[si] == '-' || spec[si] == ' ')) { sign = spec[si]; si++; }

    bool alt = false;
    if (si < spec.size() && spec[si] == '#') { alt = true; si++; }

    bool zeroPad = false;
    if (si < spec.size() && spec[si] == '0') { zeroPad = true; si++; }

    int width = 0;
    while (si < spec.size() && spec[si] >= '0' && spec[si] <= '9') width = width * 10 + (spec[si++] - '0');

    char grouping = '\0';
    if (si < spec.size() && (spec[si] == ',' || spec[si] == '_')) { grouping = spec[si]; si++; }

    int precision = -1;
    if (si < spec.size() && spec[si] == '.') {
        si++; precision = 0;
        while (si < spec.size() && spec[si] >= '0' && spec[si] <= '9') precision = precision * 10 + (spec[si++] - '0');
    }

    char type = '\0';
    if (si < spec.size()) type = spec[si++];

    std::string body;
    bool isNeg = false;
    bool isNumber = val.isNumber() || val.isObjType(ObjType::BIGINT) || val.isObjType(ObjType::FRACTION);

    if (isNumber) {
        if (type == 'b' || type == 'o' || type == 'x' || type == 'X' || type == 'd' || type == 'n' || type == 'c') {
            int64_t iv = static_cast<int64_t>(std::round(val.asFloat()));
            if (iv < 0) { isNeg = true; iv = -iv; }
            if (type == 'b') { if (iv == 0) body = "0"; else { std::string s; for (int64_t t = iv; t > 0; t >>= 1) s += (t & 1) ? '1' : '0'; std::reverse(s.begin(), s.end()); body = s; } }
            else if (type == 'o') { std::ostringstream oss; oss << std::oct << iv; body = oss.str(); }
            else if (type == 'x') { std::ostringstream oss; oss << std::hex << iv; body = oss.str(); }
            else if (type == 'X') { std::ostringstream oss; oss << std::hex << std::uppercase << iv; body = oss.str(); }
            else if (type == 'c') body = std::string(1, static_cast<char>(iv));
            else body = std::to_string(iv);
        } else {
            double dv = val.asFloat();
            if (dv < 0) { isNeg = true; dv = -dv; }
            std::ostringstream oss;
            if (type == 'e' || type == 'E') { if (precision >= 0) oss << std::scientific << std::setprecision(precision); else oss << std::scientific; oss << dv; }
            else if (type == 'f' || type == 'F') { if (precision >= 0) oss << std::fixed << std::setprecision(precision); oss << dv; }
            else if (type == '%') { double p = dv * 100.0; if (precision >= 0) oss << std::fixed << std::setprecision(precision); oss << p; body = oss.str() + "%"; }
            else { if (precision >= 0) oss << std::setprecision(precision); oss << dv; }
            if (type != '%') body = oss.str();
            if (type == 'E' || type == 'G' || type == 'F') { for (auto& ch : body) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch))); }
            if (alt && (type == 'f' || type == 'F' || type == 'g' || type == 'G' || type == '\0') && body.find('.') == std::string::npos) body += '.';
        }
    } else if (val.isString()) {
        body = val.asString();
        if (precision >= 0 && static_cast<int>(body.size()) > precision) body = body.substr(0, precision);
    } else {
        std::ostringstream oss; oss << val;
        body = oss.str();
    }

    std::string prefix;
    if (isNeg) prefix = "-";
    else if (sign == '+') prefix = "+";
    else if (sign == ' ') prefix = " ";
    if (alt && (type == 'b' || type == 'o' || type == 'x' || type == 'X')) {
        prefix += (type == 'b') ? "0b" : (type == 'o') ? "0o" : (type == 'X') ? "0X" : "0x";
    }

    if (grouping) {
        std::string grouped;
        int cnt = 0;
        for (int j = static_cast<int>(body.size()) - 1; j >= 0; --j) {
            grouped += body[j];
            if (++cnt % 3 == 0 && j > 0 && std::isdigit(static_cast<unsigned char>(body[j - 1]))) grouped += grouping;
        }
        std::reverse(grouped.begin(), grouped.end());
        body = grouped;
    }

    std::string full = prefix + body;
    int total = static_cast<int>(full.size());
    if (width > total) {
        int pad = width - total;
        if (zeroPad && align == '\0' && (isNeg || sign != '\0')) {
            full = prefix + std::string(pad, '0') + body;
        } else if (zeroPad && align == '\0') {
            full = std::string(pad, '0') + full;
        } else if (align == '<') {
            full = full + std::string(pad, fill);
        } else if (align == '^') {
            int l = pad / 2, r = pad - l;
            full = std::string(l, fill) + full + std::string(r, fill);
        } else if (align == '=') {
            full = prefix + std::string(pad, fill) + body;
        } else {
            full = std::string(pad, fill) + full;
        }
    }
    return full;
}

} // namespace jc

#ifdef _MSC_VER
#pragma warning(pop)
#endif
#endif // JC2_VALUE_H

