#ifndef JC2_VM_INTERNAL_DUNDER_NAMES_H
#define JC2_VM_INTERNAL_DUNDER_NAMES_H

#include <string>

namespace jc {

inline const std::string DUNDER_ADD = "__add__";
inline const std::string DUNDER_RADD = "__radd__";
inline const std::string DUNDER_SUB = "__sub__";
inline const std::string DUNDER_RSUB = "__rsub__";
inline const std::string DUNDER_MUL = "__mul__";
inline const std::string DUNDER_RMUL = "__rmul__";
inline const std::string DUNDER_DIV = "__div__";
inline const std::string DUNDER_RDIV = "__rdiv__";
inline const std::string DUNDER_IDIV = "__idiv__";
inline const std::string DUNDER_RIDIV = "__ridiv__";
inline const std::string DUNDER_LDIV = "__ldiv__";
inline const std::string DUNDER_RLDIV = "__rldiv__";
inline const std::string DUNDER_MOD = "__mod__";
inline const std::string DUNDER_RMOD = "__rmod__";
inline const std::string DUNDER_POW = "__pow__";
inline const std::string DUNDER_RPOW = "__rpow__";
inline const std::string DUNDER_NEG = "__neg__";
inline const std::string DUNDER_BITNOT = "__bitnot__";
inline const std::string DUNDER_BITAND = "__bitand__";
inline const std::string DUNDER_RBITAND = "__rbitand__";
inline const std::string DUNDER_BITOR = "__bitor__";
inline const std::string DUNDER_RBITOR = "__rbitor__";
inline const std::string DUNDER_BITXOR = "__bitxor__";
inline const std::string DUNDER_RBITXOR = "__rbitxor__";
inline const std::string DUNDER_LSHIFT = "__lshift__";
inline const std::string DUNDER_RLSHIFT = "__rlshift__";
inline const std::string DUNDER_RSHIFT = "__rshift__";
inline const std::string DUNDER_RRSHIFT = "__rrshift__";
inline const std::string DUNDER_EQ = "__eq__";
inline const std::string DUNDER_NEQ = "__neq__";
inline const std::string DUNDER_LT = "__lt__";
inline const std::string DUNDER_LE = "__le__";
inline const std::string DUNDER_GT = "__gt__";
inline const std::string DUNDER_GE = "__ge__";
inline const std::string DUNDER_CMP = "__cmp__";
inline const std::string DUNDER_RCMP = "__rcmp__";
inline const std::string DUNDER_GETITEM = "__getitem__";
inline const std::string DUNDER_SETITEM = "__setitem__";
inline const std::string DUNDER_GETATTR = "__getattr__";
inline const std::string DUNDER_SETATTR = "__setattr__";
inline const std::string DUNDER_CALL = "__call__";
inline const std::string DUNDER_ITER = "__iter__";
inline const std::string DUNDER_NEXT = "__next__";
inline const std::string DUNDER_STR = "__str__";
inline const std::string DUNDER_BOOL = "__bool__";
inline const std::string DUNDER_CONTAINS = "__contains__";
inline const std::string DUNDER_SUBSET = "__subsets__";
inline const std::string DUNDER_UNPACK = "__unpack__";
inline const std::string DUNDER_MAPPING = "__mapping__";

}  // namespace jc

#endif  // JC2_VM_INTERNAL_DUNDER_NAMES_H
