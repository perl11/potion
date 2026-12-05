/**\file vm-arm.c
 the AArch64 (ARM64) template jit.
 \see core/vm.c, doc/ARM64-JIT.md and doc/INTERNALS.md

 Every potion register R[x] lives in the native frame below x29, at
 x29 - (x + 1) * 8, as on x86 below %rbp. Moves, control flow, the
 integer fast paths of arithmetic and comparisons, truth tests and the
 closure upvalue accesses are emitted inline. Everything else calls the
 same C functions the bytecode VM uses (core/vm.c), with the VM's
 semantics: the integer slow paths and their type errors are the
 compile/c helpers (core/compile-c.h), which replicate the VM op by op.

 Scratch registers: x16 (IP0), x17 (IP1), x9, x10 for values, x15 for
 frame and memory offsets which do not fit an immediate.

 (c) 2008 why the lucky stiff, the freelance professor
 (c) 2014, 2026 perl11.org */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compile-c.h"
#include "opcodes.h"
#include "khash.h"
#include "table.h"

#if !defined(__aarch64__) && !defined(_M_ARM64)
#error "core/vm-arm.c requires AArch64"
#endif

#define A64(ins) ASMI((uint32_t)(ins))
#define A64_XZR  31 /* xzr as a data register, sp as a base register */
#define A64_SP   31
#define A64_FP   29
#define A64_IP0  16
#define A64_IP1  17
#define A64_ADDR 15 /* offsets beyond the immediate range */

#define A64_RET  0xd65f03c0u

/* condition codes */
#define A64_EQ 0x0
#define A64_NE 0x1
#define A64_VS 0x6
#define A64_GE 0xa
#define A64_LT 0xb
#define A64_GT 0xc
#define A64_LE 0xd

/* A helper result in x0 and an error flag in x1 (AAPCS64 returns a
   16 byte struct in x0:x1). The flag marks the errors the bytecode VM
   returns from its run-loop: PN_CHECK_NUM failures of the arithmetic
   and comparison ops, potion_sig_check of OP_CALL, and an error which a
   called jitted closure returned. The jit function then returns it. */
typedef struct { PN value; uintptr_t error; } PNArmRet;

/* set the offset of a branch, its delta in bytes from the branch itself */
static uint32_t a64_branch(uint32_t ins, long delta) {
  long imm = delta / 4;
  if ((ins & 0x7c000000u) == 0x14000000u) {          /* b, bl: imm26 */
    if (imm < -(1L << 25) || imm >= (1L << 25))
      potion_fatal("arm64 jit: branch out of range");
    return (ins & 0xfc000000u) | ((uint32_t)imm & 0x03ffffffu);
  }
  if ((ins & 0x7e000000u) == 0x36000000u) {          /* tbz, tbnz: imm14 */
    if (imm < -(1L << 13) || imm >= (1L << 13))
      potion_fatal("arm64 jit: branch out of range");
    return (ins & 0xfff8001fu) | (((uint32_t)imm & 0x3fffu) << 5);
  }
  if (imm < -(1L << 18) || imm >= (1L << 18))        /* b.cond, cbz, cbnz: imm19 */
    potion_fatal("arm64 jit: branch out of range");
  return (ins & 0xff00001fu) | (((uint32_t)imm & 0x7ffffu) << 5);
}

static void a64_patch(unsigned char *at, long delta) {
  uint32_t ins;
  memcpy(&ins, at, sizeof(ins));
  ins = a64_branch(ins, delta);
  memcpy(at, &ins, sizeof(ins));
}

/* a forward branch inside one op, landed with a64_land */
static size_t a64_fwd(Potion *P, PNAsm * volatile *asmp, uint32_t ins) {
  size_t at = (*asmp)->len;
  A64(ins);
  return at;
}

static void a64_land(PNAsm * volatile *asmp, size_t at) {
  a64_patch((*asmp)->ptr + at, (long)(*asmp)->len - (long)at);
}

/* rd = v: movz (or movn, if most 16 bit chunks are 0xffff), then movk */
static void a64_imm(Potion *P, PNAsm * volatile *asmp, unsigned rd, uint64_t v) {
  int hw, base = -1, zeros = 0, ones = 0;
  unsigned fill;
#define A64_CHUNK(hw) ((unsigned)(v >> ((hw) * 16)) & 0xffffu)
  for (hw = 0; hw < 4; hw++) {
    zeros += A64_CHUNK(hw) == 0;
    ones += A64_CHUNK(hw) == 0xffffu;
  }
  fill = ones > zeros ? 0xffffu : 0;
  for (hw = 0; hw < 4 && base < 0; hw++)
    if (A64_CHUNK(hw) != fill) base = hw;
  if (base < 0) base = 0;
  if (fill)
    A64(0x92800000u | (base << 21) | ((~A64_CHUNK(base) & 0xffffu) << 5) | rd); /* movn */
  else
    A64(0xd2800000u | (base << 21) | (A64_CHUNK(base) << 5) | rd);              /* movz */
  for (hw = base + 1; hw < 4; hw++)
    if (A64_CHUNK(hw) != fill)
      A64(0xf2800000u | (hw << 21) | (A64_CHUNK(hw) << 5) | rd);                /* movk */
#undef A64_CHUNK
}

static void a64_mov(Potion *P, PNAsm * volatile *asmp, unsigned rd, unsigned rn) {
  A64(0xaa0003e0u | (rn << 16) | rd);               /* orr xd, xzr, xn */
}

/* x15 = x29 - off, for frame slots beyond ldur/stur */
static void a64_frame_addr(Potion *P, PNAsm * volatile *asmp, long off) {
  if (off <= 4095) {
    A64(0xd1000000u | ((uint32_t)off << 10) | (A64_FP << 5) | A64_ADDR);
  } else {
    a64_imm(P, asmp, A64_ADDR, (uint64_t)off);
    A64(0xcb000000u | (A64_ADDR << 16) | (A64_FP << 5) | A64_ADDR);
  }
}

/* rt = R[reg] */
static void a64_load(Potion *P, PNAsm * volatile *asmp, unsigned rt, long reg) {
  long off = (reg + 1) * (long)sizeof(PN);
  if (off <= 256) {
    A64(0xf8400000u | (((uint32_t)-off & 0x1ffu) << 12) | (A64_FP << 5) | rt);
  } else {
    a64_frame_addr(P, asmp, off);
    A64(0xf9400000u | (A64_ADDR << 5) | rt);
  }
}

/* R[reg] = rt */
static void a64_store(Potion *P, PNAsm * volatile *asmp, unsigned rt, long reg) {
  long off = (reg + 1) * (long)sizeof(PN);
  if (off <= 256) {
    A64(0xf8000000u | (((uint32_t)-off & 0x1ffu) << 12) | (A64_FP << 5) | rt);
  } else {
    a64_frame_addr(P, asmp, off);
    A64(0xf9000000u | (A64_ADDR << 5) | rt);
  }
}

/* rt = *(PN *)(rn + off) */
static void a64_load_mem(Potion *P, PNAsm * volatile *asmp, unsigned rt,
                         unsigned rn, unsigned long off) {
  if ((off & 7) == 0 && off / 8 < 4096) {
    A64(0xf9400000u | ((uint32_t)(off / 8) << 10) | (rn << 5) | rt);
  } else {
    a64_imm(P, asmp, A64_ADDR, off);
    A64(0xf8606800u | (A64_ADDR << 16) | (rn << 5) | rt);  /* ldr xt, [xn, x15] */
  }
}

/* *(PN *)(rn + off) = rt */
static void a64_store_mem(Potion *P, PNAsm * volatile *asmp, unsigned rt,
                          unsigned rn, unsigned long off) {
  if ((off & 7) == 0 && off / 8 < 4096) {
    A64(0xf9000000u | ((uint32_t)(off / 8) << 10) | (rn << 5) | rt);
  } else {
    a64_imm(P, asmp, A64_ADDR, off);
    A64(0xf8206800u | (A64_ADDR << 16) | (rn << 5) | rt);  /* str xt, [xn, x15] */
  }
}

static void a64_call(Potion *P, PNAsm * volatile *asmp, const void *fn) {
  a64_imm(P, asmp, A64_IP0, (uint64_t)(uintptr_t)fn);
  A64(0xd63f0000u | (A64_IP0 << 5));                 /* blr x16 */
}

/* x0 = P, from the frame */
static void a64_arg_P(Potion *P, PNAsm * volatile *asmp, long start) {
  a64_load(P, asmp, 0, start - 3);
}

static void a64_epilogue(Potion *P, PNAsm * volatile *asmp) {
  A64(0x910003bfu);                                  /* mov sp, x29 */
  A64(0xa8c17bfdu);                                  /* ldp x29, x30, [sp], #16 */
  A64(A64_RET);
}

/* R[reg] = x0; a flagged error (x1) is returned from the function */
static void a64_result_or_return(Potion *P, PNAsm * volatile *asmp, long reg) {
  size_t ok;
  a64_store(P, asmp, 0, reg);
  ok = a64_fwd(P, asmp, 0xb4000001u);                /* cbz x1, ok */
  a64_epilogue(P, asmp);
  a64_land(asmp, ok);
}

/* x16 = cond ? PN_TRUE : PN_FALSE */
static void a64_bool(Potion *P, PNAsm * volatile *asmp, unsigned cond) {
  A64(0xd2800000u | ((uint32_t)PN_TRUE << 5) | A64_IP0);   /* mov x16, #TRUE */
  A64(0xd2800000u | ((uint32_t)PN_FALSE << 5) | A64_IP1);  /* mov x17, #FALSE */
  A64(0x9a800000u | (A64_IP1 << 16) | (cond << 12) | (A64_IP0 << 5) | A64_IP0); /* csel */
}

/* flags of PN_TEST(R[reg]): ne if true, eq if false or nil */
static void a64_truth(Potion *P, PNAsm * volatile *asmp, long reg) {
  a64_load(P, asmp, A64_IP0, reg);
  A64(0xf100001fu | ((uint32_t)PN_FALSE << 10) | (A64_IP0 << 5)); /* cmp x16, #FALSE */
  A64(0xfa401804u | (A64_IP0 << 5));                 /* ccmp x16, #NIL, #z, ne */
}

static PN potion_arm_local_get(PN value) {
  return PN_IS_REF(value) ? PN_DEREF(value) : value;
}

static PN potion_arm_local_set(Potion *P, PN slot, PN value) {
  if (PN_IS_REF(slot)) {
    PN_DEREF(slot) = value;
    PN_TOUCH(slot);
    return slot;
  }
  return value;
}

static void potion_arm_upval_set(Potion *P, PN ref, PN value) {
  PN_DEREF(ref) = value;
  PN_TOUCH(ref);
}

static PN potion_arm_tuple_get(PN tuple, PN index) {
  return PN_TUPLE_AT(potion_fwd(tuple), index);
}

static PN potion_arm_tuple_get_reg(PN tuple, PN index) {
  return PN_TUPLE_AT(potion_fwd(tuple), PN_INT(index));
}

/* The slow paths of the inline integer ops: the operands are not both
   integers, or the integer result overflows the tagged range. As in the VM
   only an error result ends the function: other operands are sent the
   operator ("x" + "0" returned "x0" from the function). */
#define ARM_SLOW(name) \
static PNArmRet potion_arm_##name##_slow(Potion *P, PN a, PN b) { \
  PNArmRet r; \
  r.value = pn_c_##name(P, a, b); \
  r.error = PN_TYPE(r.value) == PN_TERROR; \
  return r; \
}
ARM_SLOW(add)
ARM_SLOW(sub)
ARM_SLOW(mult)
ARM_SLOW(div)
ARM_SLOW(rem)
ARM_SLOW(bitl)
ARM_SLOW(bitr)
ARM_SLOW(lt)
ARM_SLOW(lte)
ARM_SLOW(gt)
ARM_SLOW(gte)
#undef ARM_SLOW

/* OP_CALL: R[a](R[a+1], ..., R[b-1]), as the bytecode VM calls.
   argv (argc words: self and the arguments) is the outgoing area of
   the jit frame. */
static PNArmRet potion_arm_invoke(Potion *P, PN callable, long argc, PN *argv) {
  PNArmRet r = { PN_NIL, 0 };
  vPN(Closure) cl;
  int numargs = (int)argc - 1, jitted;
  switch (PN_TYPE(callable)) {
    case PN_TVTABLE:
      argv[0] = potion_object_new(P, PN_NIL, callable);
      callable = ((struct PNVtable *)callable)->ctor;
      break;
    case PN_TCLOSURE:
      break;
    default:
      argv[0] = callable;
      callable = potion_obj_get_call(P, callable);
      r.value = PN_IS_CLOSURE(callable)
        ? potion_call(P, callable, (PN_SIZE)argc, argv) : callable;
      return r;
  }
  cl = PN_CLOSURE(callable);
  /* The VM runs the call of a bytecode closure in its own run-loop: an
     error which ends the callee (a type or argument count error) ends
     the caller too. Here the callee returns it, as error value. */
  jitted = cl->extra > 0 && PN_IS_PROTO(cl->data[0])
    && PN_PROTO(cl->data[0])->jit == cl->method;
  if (PN_IS_TUPLE(cl->sig)) {
    PN err = potion_sig_check(P, cl, cl->arity, numargs);
    if (err) {
      r.value = err;
      r.error = 1;
      return r;
    }
    if (numargs < cl->arity) {  // fill in the defaults
      PN args[cl->arity + 1];
      int i;
      for (i = 0; i < (int)argc; i++)
        args[i] = argv[i];
      potion_c_defaults(cl->sig, numargs, cl->arity, args + numargs + 1);
      r.value = potion_call(P, callable, cl->arity + 1, args);
      r.error = jitted && PN_TYPE(r.value) == PN_TERROR;
      return r;
    }
  }
  r.value = potion_call(P, callable, (PN_SIZE)argc, argv);
  r.error = jitted && PN_TYPE(r.value) == PN_TERROR;
  return r;
}

static void potion_arm_named_arg(Potion *P, PN cl, PN name, PN value, PN *r0, long base) {
  int x = potion_sig_find(P, cl, name);
  if (x < 0)
    potion_fatal("named parameter not found in signature");
  r0[-(base + x + 2)] = value;
}

void potion_arm_setup(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp) {
  A64(0xa9bf7bfdu);                                  /* stp x29, x30, [sp, #-16]! */
  A64(0x910003fdu);                                  /* mov x29, sp */
}

/* reserve the registers and the outgoing call arguments, 16 byte aligned */
void potion_arm_stack(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long need) {
  unsigned long frame = (unsigned long)(need + 15) & ~15UL;
  if (frame <= 4095) {
    A64(0xd1000000u | ((uint32_t)frame << 10) | (A64_SP << 5) | A64_SP); /* sub sp, sp, #frame */
  } else {
    a64_imm(P, asmp, A64_ADDR, frame);
    A64(0xcb206000u | (A64_ADDR << 16) | (A64_SP << 5) | A64_SP); /* sub sp, sp, x15 */
  }
}

/* (Potion *, closure, self) arrive in x0-x2: R[start-3..start-1], and self in R[0].
   The other registers start as nil: locals captured by a closure must
   hold something, and the GC scans the frame. */
void potion_arm_registers(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long start) {
  long i;
  for (i = 1; i < start - 3; i++)
    a64_store(P, asmp, A64_XZR, i);
  a64_store(P, asmp, 0, start - 3);
  a64_store(P, asmp, 1, start - 2);
  a64_store(P, asmp, 2, start - 1);
  a64_store(P, asmp, 2, 0);
}

/* argument arg is in x(3+arg), from the ninth on the caller's stack */
void potion_arm_local(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long reg, long arg) {
  unsigned n = (unsigned)(3 + arg);
  if (n < 8) {
    a64_store(P, asmp, n, reg);
  } else {
    a64_load_mem(P, asmp, A64_IP0, A64_FP, 16 + (n - 8) * sizeof(PN));
    a64_store(P, asmp, A64_IP0, reg);
  }
}

void potion_arm_upvals(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp,
                       long lregs, long start, int upc) {
  int i;
  a64_load(P, asmp, A64_IP1, start - 2);             /* the closure */
  for (i = 0; i < upc; i++) {
    a64_load_mem(P, asmp, A64_IP0, A64_IP1,
                 offsetof(struct PNClosure, data) + (i + 1) * sizeof(PN));
    a64_store(P, asmp, A64_IP0, lregs + i);
  }
}

/* dist is counted from the end of the 4 byte branch at asmj */
void potion_arm_jmpedit(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp,
                        unsigned char *asmj, int dist) {
  a64_patch(asmj, (long)dist + 4);
}

void potion_arm_move(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_load(P, asmp, A64_IP0, op.b);
  a64_store(P, asmp, A64_IP0, op.a);
}

void potion_arm_loadpn(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_imm(P, asmp, A64_IP0, (uint64_t)(PN)op.b);
  a64_store(P, asmp, A64_IP0, op.a);
}

PN potion_f_values(Potion *P, PN cl) {
  return potion_fwd(PN_PROTO(PN_CLOSURE(cl)->data[0])->values);
}

void potion_arm_loadk(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, start - 2);
  a64_call(P, asmp, potion_f_values);
  a64_load_mem(P, asmp, 0, 0, offsetof(struct PNTuple, set) + op.b * sizeof(PN));
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_self(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_load(P, asmp, A64_IP0, start - 1);
  a64_store(P, asmp, A64_IP0, op.a);
}

/* a local is a weak ref when a closure captured it, only with sub protos having upvals */
void potion_arm_getlocal(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long regs) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  PN_HAS_UPVALS(up);
  if (up) {
    a64_load(P, asmp, 0, regs + op.b);
    a64_call(P, asmp, potion_arm_local_get);
    a64_store(P, asmp, 0, op.a);
  } else {
    a64_load(P, asmp, A64_IP0, regs + op.b);
    a64_store(P, asmp, A64_IP0, op.a);
  }
}

void potion_arm_setlocal(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long regs, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  PN_HAS_UPVALS(up);
  if (up) {
    a64_arg_P(P, asmp, start);
    a64_load(P, asmp, 1, regs + op.b);
    a64_load(P, asmp, 2, op.a);
    a64_call(P, asmp, potion_arm_local_set);
    a64_store(P, asmp, 0, regs + op.b);
  } else {
    a64_load(P, asmp, A64_IP0, op.a);
    a64_store(P, asmp, A64_IP0, regs + op.b);
  }
}

void potion_arm_getupval(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long lregs) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_load(P, asmp, A64_IP0, lregs + op.b);
  a64_load_mem(P, asmp, A64_IP0, A64_IP0, offsetof(struct PNWeakRef, data));
  a64_store(P, asmp, A64_IP0, op.a);
}

/* with the write barrier of the VM */
void potion_arm_setupval(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long lregs, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, lregs + op.b);
  a64_load(P, asmp, 2, op.a);
  a64_call(P, asmp, potion_arm_upval_set);
}

void potion_arm_global(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b);
  a64_call(P, asmp, potion_define_global);
  a64_load(P, asmp, A64_IP0, op.b);
  a64_store(P, asmp, A64_IP0, op.a);
}

void potion_arm_newtuple(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_call(P, asmp, potion_tuple_empty);
  a64_store(P, asmp, 0, op.a);
}

/* the fast unchecked tuple access, with an immediate index or R[b - ASM_TPL_IMM] */
void potion_arm_gettuple(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_load(P, asmp, 0, op.a);
  if (op.b & ASM_TPL_IMM) {
    a64_load(P, asmp, 1, op.b - ASM_TPL_IMM);
    a64_call(P, asmp, potion_arm_tuple_get_reg);
  } else {
    a64_imm(P, asmp, 1, (uint64_t)op.b);
    a64_call(P, asmp, potion_arm_tuple_get);
  }
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_settuple(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b);
  a64_call(P, asmp, potion_tuple_push);
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_gettable(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_imm(P, asmp, 1, PN_NIL);
  a64_load(P, asmp, 2, op.a);
  a64_load(P, asmp, 3, op.b);
  a64_call(P, asmp, potion_table_at);
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_settable(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.a + 1);
  a64_load(P, asmp, 3, op.b);
  a64_call(P, asmp, potion_table_set);
}

void potion_arm_newlick(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  if (op.b > op.a) a64_load(P, asmp, 2, op.a + 1);
  else             a64_imm(P, asmp, 2, PN_NIL);
  if (op.b > op.a + 1) a64_load(P, asmp, 3, op.b);
  else                 a64_imm(P, asmp, 3, PN_NIL);
  a64_call(P, asmp, potion_lick);
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_getpath(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_imm(P, asmp, 1, PN_NIL);
  a64_load(P, asmp, 2, op.a);
  a64_load(P, asmp, 3, op.b);
  a64_call(P, asmp, potion_obj_get);
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_setpath(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_imm(P, asmp, 1, PN_NIL);
  a64_load(P, asmp, 2, op.a);
  a64_load(P, asmp, 3, op.a + 1);
  a64_load(P, asmp, 4, op.b);
  a64_call(P, asmp, potion_obj_set);
}

enum { ARM_ADD, ARM_SUB, ARM_MULT, ARM_DIV, ARM_REM, ARM_BITL, ARM_BITR };

/* R[a] = R[a] op R[b]: inline for two integers whose result fits, else the slow path */
static void a64_math(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp,
                     PN_SIZE pos, long start, int kind,
                     PNArmRet (*slow)(Potion *, PN, PN)) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  size_t notint, ovf = 0, ovf2 = 0, done;
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b);
  A64(0x8a020030u);                                  /* and x16, x1, x2 */
  notint = a64_fwd(P, asmp, 0x36000010u);            /* tbz x16, #0, slow */
  switch (kind) {
    case ARM_ADD:
      A64(0xd1000450u);                              /* sub x16, x2, #1 */
      A64(0xab100030u);                              /* adds x16, x1, x16 */
      ovf = a64_fwd(P, asmp, 0x54000000u | A64_VS);  /* b.vs slow */
      break;
    case ARM_SUB:
      A64(0xd1000450u);                              /* sub x16, x2, #1 */
      A64(0xeb100030u);                              /* subs x16, x1, x16 */
      ovf = a64_fwd(P, asmp, 0x54000000u | A64_VS);  /* b.vs slow */
      break;
    case ARM_MULT:
      A64(0x9341fc30u);                              /* asr x16, x1, #1 */
      A64(0xd1000451u);                              /* sub x17, x2, #1 */
      A64(0x9b117e09u);                              /* mul x9, x16, x17 */
      A64(0x9b517e0au);                              /* smulh x10, x16, x17 */
      A64(0xeb89fd5fu);                              /* cmp x10, x9, asr #63 */
      ovf = a64_fwd(P, asmp, 0x54000000u | A64_NE);  /* b.ne slow */
      A64(0xb2400130u);                              /* orr x16, x9, #1 */
      break;
    default:
      A64(0x9341fc30u);                              /* asr x16, x1, #1 */
      A64(0x9341fc51u);                              /* asr x17, x2, #1 */
      if (kind == ARM_DIV || kind == ARM_REM) {
        /* a zero divisor (sdiv gives 0, not inf/nan) and min / -1 (beyond
           the tagged range) go to the slow path */
        ovf = a64_fwd(P, asmp, 0xb4000011u);         /* cbz x17, slow */
        if (kind == ARM_DIV) {
          A64(0xb100063fu);                          /* cmn x17, #1 */
          ovf2 = a64_fwd(P, asmp, 0x54000000u | A64_EQ); /* b.eq slow */
        }
      }
      switch (kind) {
        case ARM_DIV:
          A64(0x9ad10e10u);                          /* sdiv x16, x16, x17 */
          break;
        case ARM_REM:
          A64(0x9ad10e09u);                          /* sdiv x9, x16, x17 */
          A64(0x9b11c130u);                          /* msub x16, x9, x17, x16 */
          break;
        case ARM_BITL:
          A64(0x9ad12210u);                          /* lsl x16, x16, x17 */
          break;
        case ARM_BITR:
          A64(0x9ad12a10u);                          /* asr x16, x16, x17 */
          break;
      }
      A64(0xd37ffa10u);                              /* lsl x16, x16, #1 */
      A64(0xb2400210u);                              /* orr x16, x16, #1 */
      break;
  }
  a64_store(P, asmp, A64_IP0, op.a);
  done = a64_fwd(P, asmp, 0x14000000u);              /* b done */
  a64_land(asmp, notint);
  if (ovf) a64_land(asmp, ovf);
  if (ovf2) a64_land(asmp, ovf2);
  a64_arg_P(P, asmp, start);                         /* x1, x2: the operands */
  a64_call(P, asmp, slow);
  a64_result_or_return(P, asmp, op.a);
  a64_land(asmp, done);
}

void potion_arm_add(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_ADD, potion_arm_add_slow);
}
void potion_arm_sub(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_SUB, potion_arm_sub_slow);
}
void potion_arm_mult(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_MULT, potion_arm_mult_slow);
}
void potion_arm_div(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_DIV, potion_arm_div_slow);
}
void potion_arm_rem(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_REM, potion_arm_rem_slow);
}
void potion_arm_bitl(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_BITL, potion_arm_bitl_slow);
}
void potion_arm_bitr(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_math(P, f, asmp, pos, start, ARM_BITR, potion_arm_bitr_slow);
}

/* ** of any objects, potion_pow */
void potion_arm_pow(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b);
  a64_call(P, asmp, pn_c_pow);
  a64_store(P, asmp, 0, op.a);
}

/* R[a] = R[a] cmp R[b]: two integers compare inline (signed), else the slow path.
   checked: the slow path may flag a type error, which is returned. */
static void a64_compare(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp,
                        PN_SIZE pos, long start, unsigned cond, const void *slow, int checked) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  size_t notint, done;
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b);
  A64(0x8a020030u);                                  /* and x16, x1, x2 */
  notint = a64_fwd(P, asmp, 0x36000010u);            /* tbz x16, #0, slow */
  A64(0xeb02003fu);                                  /* cmp x1, x2 */
  a64_bool(P, asmp, cond);
  a64_store(P, asmp, A64_IP0, op.a);
  done = a64_fwd(P, asmp, 0x14000000u);              /* b done */
  a64_land(asmp, notint);
  a64_arg_P(P, asmp, start);
  a64_call(P, asmp, slow);
  if (checked)
    a64_result_or_return(P, asmp, op.a);
  else
    a64_store(P, asmp, 0, op.a);
  a64_land(asmp, done);
}

void potion_arm_eq(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_compare(P, f, asmp, pos, start, A64_EQ, potion_vm_eq, 0);
}
void potion_arm_neq(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_compare(P, f, asmp, pos, start, A64_NE, potion_vm_neq, 0);
}
void potion_arm_lt(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_compare(P, f, asmp, pos, start, A64_LT, potion_arm_lt_slow, 1);
}
void potion_arm_lte(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_compare(P, f, asmp, pos, start, A64_LE, potion_arm_lte_slow, 1);
}
void potion_arm_gt(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_compare(P, f, asmp, pos, start, A64_GT, potion_arm_gt_slow, 1);
}
void potion_arm_gte(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  a64_compare(P, f, asmp, pos, start, A64_GE, potion_arm_gte_slow, 1);
}

/* R[a] = R[a] <=> R[b]: -1, 0 or 1 by the receiver's cmp method, as the VM */
void potion_arm_cmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b);
  a64_call(P, asmp, potion_vm_cmp);
  a64_store(P, asmp, 0, op.a);
}

/* R[a] = ~R[b]: a tagged integer n gives PN_NUM(~PN_INT(n)) == -n */
void potion_arm_bitn(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  size_t notint, done;
  a64_load(P, asmp, 1, op.b);
  notint = a64_fwd(P, asmp, 0x36000001u);            /* tbz x1, #0, slow */
  A64(0xcb0103f0u);                                  /* neg x16, x1 */
  a64_store(P, asmp, A64_IP0, op.a);
  done = a64_fwd(P, asmp, 0x14000000u);              /* b done */
  a64_land(asmp, notint);
  a64_arg_P(P, asmp, start);
  a64_call(P, asmp, pn_c_bitn);
  a64_store(P, asmp, 0, op.a);
  a64_land(asmp, done);
}

void potion_arm_def(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_imm(P, asmp, 1, PN_NIL);
  a64_load(P, asmp, 2, op.a);
  a64_load(P, asmp, 3, op.a + 1);
  a64_load(P, asmp, 4, op.b);
  a64_call(P, asmp, potion_def_method);
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_bind(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.b);
  a64_load(P, asmp, 2, op.a);
  a64_call(P, asmp, potion_bind);
  a64_store(P, asmp, 0, op.a);
}

void potion_arm_message(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.b);
  a64_load(P, asmp, 2, op.a);
  a64_call(P, asmp, potion_message);
  a64_store(P, asmp, 0, op.a);
}

/* a jump to the op after target: backwards known, forwards patched by jmpedit */
static void a64_jump(Potion *P, PNAsm * volatile *asmp, PN_SIZE pos, long target,
                     PNJumps *jmps, size_t *offs, int *jmpc, uint32_t ins) {
  if (target >= (long)pos) {
    jmps[*jmpc].from = (*asmp)->len;
    jmps[*jmpc].to = (PN_SIZE)(target + 1);
    (*jmpc)++;
    A64(ins);
  } else {
    A64(a64_branch(ins, (long)offs[target + 1] - (long)(*asmp)->len));
  }
}

void potion_arm_jmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos,
                    PNJumps *jmps, size_t *offs, int *jmpc) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_jump(P, asmp, pos, (long)pos + op.a, jmps, offs, jmpc, 0x14000000u); /* b */
}

void potion_arm_test(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_truth(P, asmp, op.a);
  a64_bool(P, asmp, A64_NE);
  a64_store(P, asmp, A64_IP0, op.a);
}

void potion_arm_not(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_truth(P, asmp, op.a);
  a64_bool(P, asmp, A64_EQ);
  a64_store(P, asmp, A64_IP0, op.a);
}

void potion_arm_testjmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos,
                        PNJumps *jmps, size_t *offs, int *jmpc) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_truth(P, asmp, op.a);
  a64_jump(P, asmp, pos, (long)pos + op.b, jmps, offs, jmpc, 0x54000000u | A64_NE);
}

void potion_arm_notjmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos,
                       PNJumps *jmps, size_t *offs, int *jmpc) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_truth(P, asmp, op.a);
  a64_jump(P, asmp, pos, (long)pos + op.b, jmps, offs, jmpc, 0x54000000u | A64_EQ);
}

/* R[a + index + 2] = R[b] for the parameter named R[b-1] of the closure R[a] */
void potion_arm_named(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_load(P, asmp, 2, op.b - 1);
  a64_load(P, asmp, 3, op.b);
  A64(0xd1000000u | (sizeof(PN) << 10) | (A64_FP << 5) | 4); /* x4 = &R[0] */
  a64_imm(P, asmp, 5, (uint64_t)op.a);
  a64_call(P, asmp, potion_arm_named_arg);
}

/* R[a] = R[a](R[a+1] (self), ..., R[b-1]) */
void potion_arm_call(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  int argc = op.b - op.a, i;
  for (i = 0; i < argc; i++) {
    a64_load(P, asmp, A64_IP0, op.a + 1 + i);
    a64_store_mem(P, asmp, A64_IP0, A64_SP, i * sizeof(PN));
  }
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.a);
  a64_imm(P, asmp, 2, (uint64_t)argc);
  A64(0x910003e3u);                                  /* mov x3, sp */
  a64_call(P, asmp, potion_arm_invoke);
  a64_result_or_return(P, asmp, op.a);
}

void potion_arm_callset(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.b);
  a64_call(P, asmp, potion_obj_get_callset);
  a64_store(P, asmp, 0, op.a);
}

/* not emitted by the compiler; fails at run-time as in the VM */
void potion_arm_tailcall(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  a64_imm(P, asmp, 0, (uint64_t)(uintptr_t)"OP_TAILCALL not implemented");
  a64_call(P, asmp, potion_fatal);
}

void potion_arm_return(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_load(P, asmp, 0, op.a);
  a64_epilogue(P, asmp);
}

PN potion_f_protos(Potion *P, PN cl, PN i) {
  PN protos = PN_PROTO(PN_CLOSURE(cl)->data[0])->protos;
  PN proto = PN_TUPLE_AT(protos, i);
  vPN(Closure) c = (struct PNClosure *)potion_closure_new(P, PN_PROTO(proto)->jit,
    PN_PROTO(proto)->sig, PN_TUPLE_LEN(PN_PROTO(proto)->upvals) + 1);
  c->data[0] = proto;
  return (PN)c;
}

/* OP_PROTO: a closure of the sub proto b, the next ops capture its upvals */
void potion_arm_method(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp,
                       PN_SIZE *pos, long lregs, long start, long regs) {
  PN_OP op = PN_OP_AT(f->asmb, *pos);
  PN proto = PN_TUPLE_AT(f->protos, op.b);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, start - 2);
  a64_imm(P, asmp, 2, (uint64_t)op.b);
  a64_call(P, asmp, potion_f_protos);
  a64_store(P, asmp, 0, op.a);
  PN_TUPLE_COUNT(PN_PROTO(proto)->upvals, i, {
    PN_OP capture;
    (*pos)++;
    capture = PN_OP_AT(f->asmb, *pos);
    if (capture.code == OP_GETUPVAL) {
      a64_load(P, asmp, A64_IP1, lregs + capture.b);
    } else if (capture.code == OP_GETLOCAL) {
      a64_arg_P(P, asmp, start);
      a64_load(P, asmp, 1, regs + capture.b);
      a64_call(P, asmp, potion_ref);
      a64_store(P, asmp, 0, regs + capture.b);
      a64_mov(P, asmp, A64_IP1, 0);
    } else {
      fprintf(stderr, "** missing an upval to proto %p\n", (void *)proto);
      continue;
    }
    a64_load(P, asmp, A64_IP0, op.a);                /* reload: potion_ref may move it */
    a64_store_mem(P, asmp, A64_IP1, A64_IP0,
                  offsetof(struct PNClosure, data) + (i + 1) * sizeof(PN));
  });
}

void potion_arm_class(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  a64_arg_P(P, asmp, start);
  a64_load(P, asmp, 1, op.b);
  a64_load(P, asmp, 2, op.a);
  a64_call(P, asmp, potion_vm_class);
  a64_store(P, asmp, 0, op.a);
}

/* falling off the end returns R[0], as the VM */
void potion_arm_finish(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp) {
  a64_load(P, asmp, 0, 0);
  a64_epilogue(P, asmp);
}

/* cmp w0, #uniq. A PNUniq argument is 32 bit: the upper half of x0 is undefined. */
static void a64_uniq_cmp(Potion *P, PNAsm * volatile *asmp, PNUniq uniq) {
  A64(0x52800000u | ((uniq & 0xffffu) << 5) | A64_IP0);  /* movz w16, #lo */
  A64(0x72a00000u | ((uniq >> 16) << 5) | A64_IP0);      /* movk w16, #hi, lsl #16 */
  A64(0x6b00001fu | (A64_IP0 << 16));                    /* cmp w0, w16 */
}

/* unsigned int mcache(unsigned int uniq): the khash bucket index of the method
 * with this uniq, or PN_MCACHE_MISS. The uniq arrives in w0; the upper half of
 * x0 is undefined (AAPCS64), so compare 32-bit. No GC pointers are embedded.
 *   movz w16, #uniq_lo; movk w16, #uniq_hi, lsl #16
 *   cmp  w0, w16; b.ne next; mov x0, #index; ret
 *   next: ... ; mov x0, #MISS; ret
 * a64_imm loads any bucket index, so a large table is not truncated. */
void potion_arm_mcache(Potion *P, vPN(Vtable) vt, PNAsm * volatile *asmp) {
  unsigned k;
  for (k = kh_end(vt->methods); k > kh_begin(vt->methods); k--) {
    if (kh_exist(PN, vt->methods, k - 1)) {
      size_t next;
      a64_uniq_cmp(P, asmp, PN_UNIQ(kh_key(PN, vt->methods, k - 1)));
      next = a64_fwd(P, asmp, 0x54000000u | A64_NE);     /* b.ne next */
      a64_imm(P, asmp, 0, k - 1);                        /* the bucket index */
      A64(A64_RET);
      a64_land(asmp, next);
    }
  }
  a64_imm(P, asmp, 0, PN_MCACHE_MISS);
  A64(A64_RET);
}

/* PN ivfunc(PNUniq uniq): the index of the ivar, or -1 */
void potion_arm_ivars(Potion *P, PN ivars, PNAsm * volatile *asmp) {
  PN_TUPLE_EACH(ivars, i, v, {
    size_t next;
    a64_uniq_cmp(P, asmp, PN_UNIQ(v));
    next = a64_fwd(P, asmp, 0x54000000u | A64_NE);       /* b.ne next */
    a64_imm(P, asmp, 0, (uint64_t)i);
    A64(A64_RET);
    a64_land(asmp, next);
  });
  a64_imm(P, asmp, 0, (uint64_t)-1);
  A64(A64_RET);
}

MAKE_TARGET(arm);
