/** Support for C emitted by the compile/c backend.
 * The generated code follows the bytecode VM semantics op by op (core/vm.c). */
#ifndef POTION_COMPILE_C_H
#define POTION_COMPILE_C_H
#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include "potion.h"
#include "internal.h"
#include "asm.h"

/* One slot per named instruction, not per possible callee parameter. */
typedef struct { int active, base, index; PN value; } PNCNamed;
PN potion_c_invoke(Potion *, PN *, int, int, PNCNamed *, int);
/* fill args[0..to-from) with the signature defaults of parameters from..to */
void potion_c_defaults(PN sig, int from, int to, PN *args);

/* Keep integer arithmetic identical to the VM, including tagged-range overflow to a double. */
#define PN_C_MATH3(name, oper, builtin) \
static inline PN pn_c_##name(Potion *P, PN x, PN y) { \
  intptr_t z; \
  if (PN_IS_INT(x) && PN_IS_INT(y)) { \
    if (__builtin_##builtin##_overflow(PN_INT(x), PN_INT(y), &z) \
        || z > PN_INT(INTPTR_MAX) || z < PN_INT(INTPTR_MIN)) \
      return potion_double(P, PN_DBL(x) oper PN_DBL(y)); \
    return PN_NUM(z); \
  } \
  return potion_obj_##name(P, x, y); \
}
PN_C_MATH3(add, +, add)
PN_C_MATH3(sub, -, sub)
PN_C_MATH3(mult, *, mul)
#undef PN_C_MATH3

#define PN_C_MATH2(name, oper) \
static inline PN pn_c_##name(Potion *P, PN x, PN y) { \
  if (PN_IS_INT(x) && PN_IS_INT(y)) return PN_NUM(PN_INT(x) oper PN_INT(y)); \
  return potion_obj_##name(P, x, y); \
}
static inline PN pn_c_div(Potion *P, PN x, PN y) { return potion_div(P, x, y); }
static inline PN pn_c_rem(Potion *P, PN x, PN y) { return potion_rem(P, x, y); }
PN_C_MATH2(bitl, <<)
PN_C_MATH2(bitr, >>)
#undef PN_C_MATH2

#define PN_C_NUMCMP(name, cmp) \
static inline PN pn_c_##name(Potion *P, PN x, PN y) { \
  if (PN_IS_INT(x) && PN_IS_INT(y)) return PN_BOOL(PN_INT(x) cmp PN_INT(y)); \
  PN_CHECK_NUM(x); PN_CHECK_NUM(y); \
  return PN_BOOL(PN_DBL(x) cmp PN_DBL(y)); \
}
PN_C_NUMCMP(lt, <)
PN_C_NUMCMP(lte, <=)
PN_C_NUMCMP(gt, >)
PN_C_NUMCMP(gte, >=)
#undef PN_C_NUMCMP

static inline PN pn_c_pow(Potion *P, PN x, PN y) {
  return PN_NUM((int)pow((double)PN_INT(x), (double)PN_INT(y)));
}
static inline PN pn_c_bitn(Potion *P, PN x) {
  return PN_IS_INT(x) ? PN_NUM(~PN_INT(x)) : potion_obj_bitn(P, x);
}
#endif
