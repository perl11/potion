/**\file vm.c
the vm execution loop, the "bytecode interpreter". correct but slower than the jit.

usage: -B, -Dt or automatically when no jit is available for your architecture.

Potion uses a two-address register-based bytecode VM that is nearly a
word-for-word copy of Lua's. The code is all different, but the
bytecode is nearly identical.  See
http://luaforge.net/docman/83/98/ANoFrillsIntroToLua51VMInstructions.pdf
or http://www.lua.org/doc/jucs05.pdf

It is even more space-efficient than a simple stack-based VM, and of course faster.
Each 32-bit op word contains the op and its two arguments. I.e. the first address R(A)
is always modified, as in a stack vm. A full non-destructive three-address scheme
R(D) = OP R(A), R(B) is not needed.

  - MOVE (pos)		 	copy value between registers R(A)=R(B)
  - LOADK (pos, need)  	 	load a constant into a register R(A)=value[B]
  - LOADPN (pos)	 	load a PN value into a register R(A)=B
  - SELF (pos, need)   	 	prepare an object method for calling
   			 	R(A+1) := R(B); R(A) := R(B)[RK(C)]
  - GETLOCAL (pos, regs)	read a local into a register R(A)=local[B])
  - SETLOCAL (pos, regs)	write a register value into a local local[A]=R(B)
  - GETUPVAL (pos, lregs)	read an upvalue (upper scope) R(A)=upval[B]
  - SETUPVAL (pos, lregs)	write to an upvalue upval[A]=R(B)
  - GLOBAL (pos, need)	 	returns a global (for get or set) name R(A)= value R(B)
  - NEWTUPLE (pos, need)	create tuple  R(A)=()
  - GETTUPLE (pos, need)       	get tuple key R(A)=R(A)(B&1024?R(B):B)
  - SETTUPLE (pos, need)	write register into tuple key R(A)=push(R(A), R(B)
  - GETTABLE (pos, need)       	get table entry R(A)=R(A){B}
  - SETTABLE (pos, need)	write register into a table entry R(A) = R(A){R(A+1)} = R(B)
  - NEWLICK (pos, need)	 	create lick. R(A) := {} (size = B,C)
  - GETPATH (pos, need)	 	read obj field obj_get(R(A), R(B)) 
  - SETPATH (pos, need)	 	write into obj field obj_set(R(A), R(A+1), R(B))
  - ADD (pos, need)	 	R(A) = R(A) + R(B)
  - SUB (pos, need)	 	R(A) = R(A) - R(B)
  - MULT (pos, need)                -"-
  - DIV (pos, need)
  - REM (pos, need)
  - POW (pos, need)
  - NOT (pos)		 	R(A) = !R(A)
  - CMP (pos)                   R(A) = int( R(B) - R(A) )
  - NEQ (pos)                   R(A) = R(A) != R(B)
  - EQ (pos)		 	R(A) = R(A) == R(B)
  - LT (pos)		 	R(A) = R(A) < R(B)
  - LTE (pos)		 	R(A) = R(A) <= R(B)
  - GT (pos)                    R(A) = R(A) > R(B)
  - GTE (pos)                   R(A) = R(A) >= R(B)
  - BITN (pos, need)            R(A) = ~R(B)
  - BITL (pos, need)            R(A) = R(A) << R(B)
  - BITR (pos, need)            R(A) = R(A) >> R(B)
  - DEF (pos, need)	 	def_method(R(A), R(A+1), R(B)) define a method for an object 
  - BIND (pos, need)   	 	bind(R(A), R(B)) method lookup for receiver A and message B
   				http://piumarta.com/software/cola/colas-whitepaper.pdf
  - MSG (pos, need)	 	message(R(A), R(B))  call a method of an object
  - JMP (pos, jmps, offs, &jmpc) pos += R(A)
  - TEST (pos)		 	R(A) = bool R(A)
  - TESTJMP (pos, jmps, offs, &jmpc) if R(A) pos += R(B)
  - NOTJMP (pos, jmps, offs, &jmpc)  if !R(A) pos += R(B)
  - NAMED (pos, need)	 	assign named args before a CALL
  - CALL (pos, need)	 	call a function. R(A),...:= R(A)(R(A+1),...,R(A+B-1)
  - CALLSET (pos, need)		get default writer for R(B) R(A)=get_callset(R(B))
  - TAILCALL(pos, need)	 	? jumps back to the function entry (TODO)
  - RETURN (pos)	 	return R(A), ... ,R(A+B-2)
  - PROTO (&pos, lregs, need, regs) define a method prototype
  - CLASS (pos, need)    	R(A) = vm_class(R(B), R(A)) creates class from closure B and parent A
  - DEBUG (pos)	                set ast to lineno

(c) 2008 why the lucky stiff, the freelance professor
(c) 2013-2015 by perl11 org
*/
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include "potion.h"
#include "internal.h"
#include "opcodes.h"
#include "asm.h"
#include "khash.h"
#include "table.h"

#if defined(POTION_JIT_TARGET) && defined(JIT_DEBUG)
#  if defined(HAVE_LIBDISASM)
#    include <libdis.h>
#  else
#    if defined(HAVE_LIBUDIS86)
#      include <udis86.h>
#    endif
// libdistorm64 has no usable headers yet
#  endif
#endif

//#define DEBUG_PROTO_DEBUG_LOOP
#define DEBUG_IN_C
#include <dlfcn.h>
#ifdef DEBUG_IN_C
enum {
  DBG_STEP = 0,
  DBG_NEXT,
  DBG_RUN,
  DBG_QUIT,
  DBG_EXIT
};
static PN (*pn_readline)(Potion *, PN, PN, PN);
#else
#include "ast.h"
#endif

/* ---- commands shared by the c debugger (-d) and the interactive loop ---- */
#define DBG_MAXBP 64
#define DBG_MAXNAMES 1024
static int dbg_bp[DBG_MAXBP], dbg_nbp, dbg_running, dbg_over;
static long dbg_over_depth; /* :n: stop again at the next line of this frame, not in the calls it makes */

static int dbg_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* print the sorted string names of a tuple that start with PREFIX (nothing is allocated in
 * between: the pointers into the strings stay valid) */
static int dbg_print_names(PN names, const char *prefix, const char *indent) {
  char *list[DBG_MAXNAMES];
  size_t i, n = 0, plen = strlen(prefix);
  if (!PN_IS_TUPLE(names)) return 0;
  for (i = 0; i < PN_TUPLE_LEN(names) && n < DBG_MAXNAMES; i++) {
    PN s = PN_TUPLE_AT(names, i);
    if (PN_IS_STR(s) && !strncmp(PN_STR_PTR(s), prefix, plen)) list[n++] = PN_STR_PTR(s);
  }
  qsort(list, n, sizeof(char *), dbg_cmp);
  for (i = 0; i < n; i++) printf("%s%s\n", indent, list[i]);
  return (int)n;
}

/* the keys of the method table of vtable VT whose value is a bytecode closure (VMONLY) or any */
static PN dbg_method_names(Potion *P, PN vt, int vmonly) {
  PN out = PN_TUP0();
  unsigned k;
  for (k = 0; ; k++) {
    struct PNTable *t = (struct PNTable *)potion_fwd((PN)((struct PNVtable *)potion_fwd(vt))->methods);
    PN key, val;
    if (k >= kh_end(t)) break;
    if (!kh_exist(PN, t, k)) continue;
    key = kh_key(PN, t, k); val = kh_val(PN, t, k);
    if (PN_IS_STR(key) && (!vmonly || (PN_IS_CLOSURE(val)
                                       && PN_CLOSURE(val)->method == (PN_F)potion_vm_proto)))
      out = PN_PUSH(out, key);
  }
  return out;
}

/** `:subs`, `:classes`, `:methods CLASS`, `:b LINE`/`:break LINE`, `:B LINE`, `:bl`/`:list`
 * of the debugger and the interactive loop.
 * \return 1 if LINE was one of these commands (and has been run), else 0. */
int potion_debug_cmd(Potion *P, const char *line) {
  int i, n;
  if (line[0] != ':') return 0;
  if (!strcmp(line, ":subs")) { /* the closures defined in the lobby */
    dbg_print_names(dbg_method_names(P, PN_VTABLE(PN_TLOBBY), 1), "", "");
    return 1;
  }
  if (!strcmp(line, ":classes")) {
    for (i = 0; i < (int)PN_FLEX_SIZE(P->vts); i++) {
      PN vt = PN_FLEX_AT(P->vts, i);
      if (vt && ((struct PNVtable *)vt)->type > PN_TUSER && PN_IS_STR(((struct PNVtable *)vt)->name)
          && PN_STR_PTR(((struct PNVtable *)vt)->name)[0] != '<') /* not a <metaclass: X> */
        printf("%s\n", PN_STR_PTR(((struct PNVtable *)vt)->name));
    }
    return 1;
  }
  if (!strncmp(line, ":methods", 8) && (line[8] == ' ' || !line[8])) {
    const char *cls = line + 8;
    while (*cls == ' ') cls++;
    if (!*cls) { puts("usage: :methods CLASS"); return 1; }
    PN vt = potion_class_find(P, potion_str(P, cls));
    n = 0;
    if (vt && PN_IS_PTR(vt) && PN_TYPE(vt) == PN_TVTABLE)
      n += dbg_print_names(dbg_method_names(P, vt, 0), "", "");
    if (!n) printf("no methods found for class %s\n", cls);
    return 1;
  }
  if (!strncmp(line, ":b ", 3) || !strncmp(line, ":break ", 7) || !strncmp(line, ":B ", 3)) {
    int ln = atoi(line + (line[2] == 'r' ? 7 : 3));
    if (ln <= 0) { puts("usage: :b LINE (or :break LINE), :B LINE"); return 1; }
    for (i = 0; i < dbg_nbp && dbg_bp[i] != ln; i++);
    if (line[1] == 'b') {
      if (i < dbg_nbp) printf("breakpoint at line %d exists\n", ln);
      else if (dbg_nbp >= DBG_MAXBP) puts("too many breakpoints");
      else { dbg_bp[dbg_nbp++] = ln; printf("breakpoint at line %d\n", ln); }
    } else if (i < dbg_nbp) {
      dbg_bp[i] = dbg_bp[--dbg_nbp];
      printf("breakpoint at line %d removed\n", ln);
    } else printf("no breakpoint at line %d\n", ln);
    return 1;
  }
  if (!strcmp(line, ":bl") || !strcmp(line, ":list")) {
    if (!dbg_nbp) puts("no breakpoints");
    for (i = 0; i < dbg_nbp; i++) printf("breakpoint at line %d\n", dbg_bp[i]);
    return 1;
  }
  return 0;
}

static int dbg_at_breakpoint(int line) {
  int i;
  for (i = 0; i < dbg_nbp; i++) if (dbg_bp[i] == line) return 1;
  return 0;
}

#if DEBUG
extern const struct {
  const char *name;
  const u8 args;
} potion_ops[];

#define STRINGIFY(_obj) ({PN str=potion_send(_obj,PN_string);str?PN_STR_PTR(str):"";})
#endif

#ifdef POTION_JIT_TARGET
#if (POTION_JIT_TARGET == POTION_X86)
extern PNTarget potion_target_x86;
#elif (POTION_JIT_TARGET == POTION_PPC)
extern PNTarget potion_target_ppc;
#elif (POTION_JIT_TARGET == POTION_ARM)
extern PNTarget potion_target_arm;
#endif
#endif

void potion_vm_init(Potion *P) {
#ifdef POTION_JIT_TARGET
#if (POTION_JIT_TARGET == POTION_X86)
  P->target = potion_target_x86;
#elif (POTION_JIT_TARGET == POTION_PPC)
  P->target = potion_target_ppc;
#elif (POTION_JIT_TARGET == POTION_ARM)
  P->target = potion_target_arm;
#endif
#endif
}

/* Signature walking without allocation. A sig is a flat tuple of entries
 * `name [type|modifier [':' default]]`; potion_sig_at() builds a fresh tuple per
 * entry and rescans from the start, which made every call of a function with
 * many parameters quadratic and allocating. */
static PN_SIZE sig_name_pos(struct PNTuple *t, PN_SIZE j) {
  while (j < t->len && !PN_IS_STR((PN)t->set[j])) j++;
  return j;
}
/* the entry at j (a name position): its length 1..3, with type and default */
static int sig_entry(struct PNTuple *t, PN_SIZE j, PN *typ, PN *dflt) {
  int len = 1;
  *typ = PN_NIL; *dflt = PN_NIL;
  if (j + 1 < t->len && PN_IS_INT((PN)t->set[j + 1])) {
    *typ = (PN)t->set[j + 1];
    len = 2;
    if (j + 2 < t->len && *typ == PN_NUM(':')) {
      *dflt = (PN)t->set[j + 2];
      len = 3;
    }
  }
  return len;
}
/* position of the idx-th entry (zero based), t->len if there is none */
static PN_SIZE sig_pos(struct PNTuple *t, int idx) {
  PN_SIZE j = sig_name_pos(t, 0);
  PN typ, dflt;
  while (idx-- > 0 && j < t->len)
    j = sig_name_pos(t, j + sig_entry(t, j, &typ, &dflt));
  return j;
}
/* fill R[a+2+numargs .. a+2+arity) with the defaults of the parameters a call omits */
static void sig_defaults(struct PNTuple *sg, int numargs, int arity, PN *dst) {
  PN_SIZE j = sig_pos(sg, numargs);
  int i;
  for (i = numargs; i < arity; i++) {
    PN typ, dflt;
    int el = j < sg->len ? sig_entry(sg, j, &typ, &dflt) : 0;
    if (el) // default or zero: && !filled by NAMED (?)
      dst[i] = el == 3 ? dflt : potion_type_default(PN_INT(typ));
    j = sig_name_pos(sg, j + el);
  }
}

/**
 entrypoint for all bytecode methods from the C api. \see potion_test_eval()
 \param cl PNClosure to be called
 \param self PN - sets self (ignored for most user defined functions).
                  if self is a int < 10 it defines the number of args provided
 \param ... - arguments to the cl

 \verbatim
   add = potion_eval(P, potion_str(P, "(x=N|y=N): x + y."));
   addfn = PN_CLOSURE_F(add); // i.e. potion_vm_proto
   num = addfn(P, add, 2, PN_NUM(3), PN_NUM(5));
   num = addfn(P, add, 1, PN_NUM(3)); // 1 arg provided, 2nd arg=0
 \endverbatim

 Note that methods with optional arguments ... are not very safe to call.
 potion_vm_proto() does not know the number of arguments on the stack.
 So it checks for all optional args the matching type.
 You can help by providing numargs as self argument if numargs < 10. */
PN potion_vm_proto(Potion *P, PN cl, PN self, ...) {
  PN ary = PN_NIL;
  vPN(Proto) f = (struct PNProto *)PN_CLOSURE(cl)->data[0];
  if (PN_IS_TUPLE(f->sig)) {
    PN_SIZE i;
    int arity = PN_CLOSURE(cl)->arity;
    int minargs = PN_CLOSURE(cl)->minargs;
    int numargs = 0;
    va_list args;
    ary = PN_TUP0();
    va_start(args, self);
    if (self < 10) {
      numargs = self;
      self = 0;
    }
    struct PNTuple * volatile sg = (struct PNTuple *)potion_fwd(f->sig);
    PN_SIZE j = sig_name_pos(sg, 0);
    for (i=0; i < arity; i++) {
      PN typ, dflt;
      int el = j < sg->len ? sig_entry(sg, j, &typ, &dflt) : 0;
      if (i < minargs || el < 2) { //mandatory or no type
        ary = PN_PUSH(ary, va_arg(args, PN));
      } else { //vararg call heuristic: check type of stack var, replace with default
        PN arg = va_arg(args, PN);
        char type = (char)(el > 2
			   ? potion_type_char(PN_TYPE(dflt))
			   : PN_INT(typ));
        if ((numargs && (i >= numargs)) //numargs provided via self
	  || PN_IS_FFIPTR(arg)
	  || (type && (potion_type_char(PN_TYPE(arg)) != type))) { //replace with default
          // default value or 0
          ary = PN_PUSH(ary, el == 3 ? dflt : potion_type_default(type));
        } else {
          ary = PN_PUSH(ary, arg);
        }
      }
      sg = (struct PNTuple *)potion_fwd(f->sig); /* the pushes may have moved it */
      j = sig_name_pos(sg, j + el);
    }
    va_end(args);
  }
  return potion_vm(P, (PN)f, self, ary,
    PN_CLOSURE(cl)->extra - 1, &PN_CLOSURE(cl)->data[1]);
}

/** implements the class op
    creates a class (or type) from a closure and parent class with obj ivars
 */
PN potion_vm_class(Potion *P, PN cl, PN self) {
  if (PN_TYPE(cl) == PN_TCLOSURE) {
    vPN(Proto) proto = PN_PROTO(PN_CLOSURE(cl)->data[0]);
    PN ivars = potion_tuple_with_size(P, PN_TUPLE_LEN(proto->paths));
    PN_TUPLE_EACH(proto->paths, i, v, {
      PN_TUPLE_AT(ivars, i) = PN_TUPLE_AT(proto->values, PN_INT(v));
    });
    return potion_class(P, cl, self, ivars);
  }

  return potion_class(P, PN_NIL, self, cl);
}

#define STACK_MAX 4096

#define CASE_OP(name, args) case OP_##name: target->op[OP_##name]args; break;

PN_F potion_jit_proto(Potion *P, PN proto) {
  long regs = 0, lregs = 0, need = 0, rsp = 0, argx = 0, protoargs = 4;
  PN_SIZE pos;
  PNJumps *jmps; size_t *offs; int jmpc = 0, jmpi = 0;
  vPN(Proto) f = (struct PNProto *)proto;
  if (f->cfunc) return f->jit = (PN_F)potion_c_proto;
  long upc = PN_TUPLE_LEN(f->upvals);
  PNAsm * volatile asmb = potion_asm_new(P);
  u8 *fn;
  PNTarget *target = &P->target;
  /* one jump slot and one offset per op: a fixed array overflowed (stack smash)
   * for functions with more than 1024 ops */
  size_t nops = PN_FLEX_SIZE(f->asmb) / sizeof(PN_OP) + 1;
  jmps = malloc(nops * sizeof(PNJumps));
  offs = malloc(nops * sizeof(size_t));
  if (!jmps || !offs) potion_allocation_error();
  target->setup(P, f, &asmb);
  DBG_t("-- run-time --\n");

  // calculate needed stackspace. nested protos may need more.
  if (PN_TUPLE_LEN(f->protos) > 0) {
    PN_SIZE j;
    vPN(Tuple) tp = (vPN(Tuple)) potion_fwd(f->protos);
    DBG_vt(";  %d subprotos\n", tp->len);
    for (j=0; j < tp->len; j++) {
      PN proto2 = (PN)tp->set[j];
      vPN(Proto) f2 = (struct PNProto *)proto2;
      long p2args;
      f2->arity = potion_sig_arity(P, f2->sig);
      p2args = 3 + f2->arity;
      if (f2->jit == NULL)
        potion_jit_proto(P, proto2);
      if (p2args > protoargs) {
	DBG_vt(";  extend stack from %ld to %ld\n", protoargs, p2args);
        protoargs = p2args;
      }
    }
  }

  regs = PN_INT(f->stack);
  lregs = regs + PN_TUPLE_LEN(f->locals);
  need = lregs + upc + 3;
  /* single-byte indirect -(regn)%ebp addressing only works
     up to 14 (64bit) or 29 (32bit) words */
#ifdef DEBUG
  if (((need + 1) * sizeof(PN)) >= 0x7f)
    DBG_c("Warning: %ld registers too many, used %ld, max %d.\n",
	  need-30/(PN_SIZE_T/4)+1, need, 30/(PN_SIZE_T/4)-1);
#endif
  //assert((((need + 1) * sizeof(PN)) < 0x7f));
#if defined(POTION_JIT_TARGET) && (POTION_JIT_TARGET == POTION_X86) && PN_SIZE_T == 8
  /* SysV: a native with more than 3 user arguments reads the stack slots (the
   * args 6..10 of the widest native); the jit pads them with nil, so the frame
   * must have room below rsp */
  if (protoargs < 6) protoargs = 6;
#endif
#ifdef _WIN64
  /* Win64: argument n >= 4 is stored at 8*n(%rsp), above the 32 byte shadow space, so every
   * outgoing argument needs a word (SysV only has the arguments beyond the sixth on the stack).
   * The C helpers called by the jit take up to 5 arguments (potion_obj_set, potion_def_method),
   * and every call site is padded with nil up to 10 C slots (X86_PAD_MAX). */
  if (protoargs < 12) protoargs = 12;
#endif
  /* the widest call of this function: P, closure and self + the arguments are written below the
   * stack pointer; only the nested protos' arities were counted, so a call with more arguments
   * than any nested sub (9 arguments to a sub with none, a wide native) overwrote the frame.
   * The arm jit passes self and the arguments of OP_CALL in the same outgoing area. */
  for (pos = 0; pos < PN_OP_LEN(f->asmb); pos++) {
    PN_OP op = PN_OP_AT(f->asmb, pos);
    if (op.code == OP_CALL && op.b - op.a + 2 > protoargs)
      protoargs = op.b - op.a + 2;
  }
  rsp = (need + protoargs) * sizeof(PN);

  target->stack(P, f, &asmb, rsp);
  target->registers(P, f, &asmb, need);

  // Read locals
  if (PN_IS_TUPLE(f->sig)) {
    PN_SIZE i;
    vPN(Tuple) t = (vPN(Tuple)) potion_fwd(f->sig);
    for (i=0; i < t->len; i++) {
      PN v = (PN)t->set[i];
      // arg names, except string default
      if (PN_IS_STR(v) && !(i>0 && PN_IS_INT(t->set[i-1]) && t->set[i-1] == PN_NUM(':'))) {
        PN_SIZE num = PN_GET(f->locals, v);
        if (num != PN_NONE)
          target->local(P, f, &asmb, regs + num, argx);
        argx++;
      }
    }
  }
  DBG_t("; %ld locals, %ld regs, %ld upc, sig=%s\n", argx, regs, upc, AS_STR(f->sig));
  f->arity = argx;

  // if CL passed in with upvals, load them
  if (upc > 0)
    target->upvals(P, f, &asmb, lregs, need, upc);

  for (pos = 0; pos < PN_FLEX_SIZE(f->asmb) / sizeof(PN_OP); pos++) {
    offs[pos] = asmb->len;
    for (jmpi = 0; jmpi < jmpc; jmpi++) {
      if (jmps[jmpi].to == pos) {
        unsigned char *asmj = asmb->ptr + jmps[jmpi].from;
        target->jmpedit(P, f, &asmb, asmj, asmb->len - (jmps[jmpi].from + 4));
      }
    }

    switch (PN_OP_AT(f->asmb, pos).code) {
      CASE_OP(MOVE, (P, f, &asmb, pos, 0, 0, 0, 0))	// copy value between registers
      CASE_OP(LOADK, (P, f, &asmb, pos, need, 0, 0, 0))  // load a constant into a register
      CASE_OP(LOADPN, (P, f, &asmb, pos, 0, 0, 0, 0))	// load a value into a register
      CASE_OP(SELF, (P, f, &asmb, pos, need, 0, 0, 0))   // prepare an object method for calling
						// R[a+1] := R[b]; R[a] := R[b][RK[c]]
      CASE_OP(GETLOCAL, (P, f, &asmb, pos, regs, 0, 0, 0))// read a local into a register
      CASE_OP(SETLOCAL, (P, f, &asmb, pos, regs, need, 0, 0))// write a register value into a local
      CASE_OP(GETUPVAL, (P, f, &asmb, pos, lregs, 0, 0, 0))// read an upvalue (upper scope)
      CASE_OP(SETUPVAL, (P, f, &asmb, pos, lregs, need, 0, 0))// write to an upvalue
      CASE_OP(GLOBAL, (P, f, &asmb, pos, need, 0, 0, 0))	 // returns a global (for get or set)
      CASE_OP(NEWTUPLE, (P, f, &asmb, pos, need, 0, 0, 0))// create tuple
      CASE_OP(GETTUPLE, (P, f, &asmb, pos, need, 0, 0, 0))// get tuple key (fast and unsafe)
      CASE_OP(SETTUPLE, (P, f, &asmb, pos, need, 0, 0, 0))// write register into tuple key
      CASE_OP(GETTABLE, (P, f, &asmb, pos, need, 0, 0, 0))// get table key
      CASE_OP(SETTABLE, (P, f, &asmb, pos, need, 0, 0, 0))// write register into a table entry
      CASE_OP(NEWLICK, (P, f, &asmb, pos, need, 0, 0, 0))// create lick. R[a] := {} (size = b,c)
      CASE_OP(GETPATH, (P, f, &asmb, pos, need, 0, 0, 0))// read obj field into register
      CASE_OP(SETPATH, (P, f, &asmb, pos, need, 0, 0, 0))// write into obj field
      CASE_OP(ADD, (P, f, &asmb, pos, need, 0, 0, 0))	// a = b + c
      CASE_OP(SUB, (P, f, &asmb, pos, need, 0, 0, 0))	// a = b - c
      CASE_OP(MULT, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(DIV, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(REM, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(POW, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(NEQ, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(EQ, (P, f, &asmb, pos, need, 0, 0, 0))	// if ((RK[b] == RK[c]) ~= a) then PC++
      CASE_OP(LT, (P, f, &asmb, pos, need, 0, 0, 0))	// if ((RK[b] <  RK[c]) ~= a) then PC++
      CASE_OP(LTE, (P, f, &asmb, pos, need, 0, 0, 0))	// if ((RK[b] <= RK[c]) ~= a) then PC++
      CASE_OP(GT, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(GTE, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(BITN, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(BITL, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(BITR, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(DEF, (P, f, &asmb, pos, need, 0, 0, 0))	// define a method for an object
      CASE_OP(BIND, (P, f, &asmb, pos, need, 0, 0, 0))   // extend obj by set a binding
						// http://piumarta.com/software/cola/colas-whitepaper.pdf
      CASE_OP(MSG, (P, f, &asmb, pos, need, 0, 0, 0))	// call a method of an object
      CASE_OP(JMP, (P, f, &asmb, pos, (uintptr_t)jmps, (uintptr_t)offs,
                    (uintptr_t)&jmpc, 0))		// PC += sBx
      CASE_OP(TEST, (P, f, &asmb, pos, 0, 0, 0, 0))	// if not (R[a] <=> C) then PC++
      CASE_OP(NOT, (P, f, &asmb, pos, 0, 0, 0, 0))	// a = not b
      CASE_OP(CMP, (P, f, &asmb, pos, need, 0, 0, 0))
      CASE_OP(TESTJMP, (P, f, &asmb, pos, (uintptr_t)jmps, (uintptr_t)offs,
                        (uintptr_t)&jmpc, 0))
      CASE_OP(NOTJMP, (P, f, &asmb, pos, (uintptr_t)jmps, (uintptr_t)offs,
                       (uintptr_t)&jmpc, 0))
      CASE_OP(NAMED, (P, f, &asmb, pos, need, 0, 0, 0))	// assign named args before a CALL
      CASE_OP(CALL, (P, f, &asmb, pos, need, 0, 0, 0))	// call a function. R[a],...:= R[a]( R[a+1],...,R[a+b-1] )
      CASE_OP(CALLSET, (P, f, &asmb, pos, need, 0, 0, 0))//? set return register to write to
      //CASE_OP(TAILCALL, (P, f, &asmb, pos, need, 0, 0, 0))//? jump back to the function
      CASE_OP(RETURN, (P, f, &asmb, pos, 0, 0, 0, 0))	// return R[a], ... ,R[a+b-2]
      CASE_OP(PROTO, (P, f, &asmb, (uintptr_t)&pos, lregs, need, regs, 0))// define function prototype
      CASE_OP(CLASS, (P, f, &asmb, pos, need, 0, 0, 0)) // find class for register value
      //CASE_OP(DEBUG, (P, f, &asmb, pos, need)) // set lineno and filename
      case OP_DEBUG: break; // skip ast debugging in jit
    }
  }

  target->finish(P, f, &asmb);

  fn = (u8*)PN_ALLOC_FUNC(asmb->len);
  /* PN_ALLOC_FUNC (mmap PROT_WRITE|PROT_EXEC) fails on kernels that enforce W^X
   * (NetBSD): fail with a diagnosable error instead of copying into NULL */
  if (fn == NULL)
    potion_fatal("JIT code allocation failed (W^X kernel enforcement?) "
                 "-- rebuild with JIT disabled or run with -B/--bytecode");
#if defined(JIT_DEBUG)
  if (P->flags & DEBUG_JIT) {
    #include "vm-dis.c"
  }
#endif
  potion_jit_write_protect(0);
  PN_MEMCPY_N(fn, asmb->ptr, u8, asmb->len);
#if defined(__GNUC__) || defined(__clang__)
  __builtin___clear_cache((char *)fn, (char *)fn + asmb->len);
#endif
  potion_jit_write_protect(1);
  free(jmps);
  free(offs);
  return f->jit = (PN_F)fn;
}

#define PN_VM_MATH2(name, oper)                                   \
  if (PN_IS_INT(reg[op.a]) && PN_IS_INT(reg[op.b]))		  \
    reg[op.a] = PN_NUM(PN_INT(reg[op.a]) oper PN_INT(reg[op.b])); \
  else                                                          \
    reg[op.a] = potion_obj_##name(P, reg[op.a], reg[op.b]);

#if (defined(__clang__) && \
     ((!defined(__apple_build_version__) &&                       \
       ((__clang_major__ > 3) || (__clang_major__ == 3 && __clang_minor__ >= 8))) \
      || (defined(__apple_build_version__) && (__clang_major__ >= 7))))  \
  || (defined(__GNUC__) && __GNUC__ >= 5)
/* integer op overflow promotes to double, not bigint yet. The type generic builtins
   check the pointer-wide intptr_t (long has 32 bit on Win64). */
# define PN_VM_MATH3(name, oper, ov)				  \
  if (PN_IS_INT(reg[op.a]) && PN_IS_INT(reg[op.b])) {		  \
    if (__builtin_##ov##_overflow(PN_INT(reg[op.a]), PN_INT(reg[op.b]), (intptr_t*)&val) \
        || ((intptr_t)val > PN_INT(INTPTR_MAX))                   \
        || ((intptr_t)val < PN_INT(INTPTR_MIN)))                 \
      reg[op.a] = potion_double(P, PN_DBL(reg[op.a]) oper PN_DBL(reg[op.b])); \
    else                                                          \
      reg[op.a] = PN_NUM((intptr_t)val);                          \
  }                                                                \
  else                                                             \
    reg[op.a] = potion_obj_##name(P, reg[op.a], reg[op.b]);
#else
/* overflow detection only with gcc-5 or clang-3.6 builtins, or jit.
   or super slow as in perl5 */
# define PN_VM_MATH3(name, oper, ov)  PN_VM_MATH2(name, oper)
#endif

// TODO: support str1 < str2, or list1 < list2? (i.e. call the cmp method)
#define PN_VM_NUMCMP(cmp, fn)					  \
  if (PN_IS_INT(reg[op.a]) && PN_IS_INT(reg[op.b]))		  \
    reg[op.a] = PN_BOOL(PN_INT(reg[op.a]) cmp PN_INT(reg[op.b])); \
  else {                                                          \
    reg[op.a] = fn(P, reg[op.a], reg[op.b]);                      \
    if (PN_TYPE(reg[op.a]) == PN_TERROR) return reg[op.a];        \
  }

/* Slow path of lt/lte/gt/gte for a non-integer operand, shared by the VM,
   the jits (which only inline the int/int case) and compiled C: doubles
   compare by value, other types are a type error (not a segfault). */
#define POTION_VM_NUMCMP_FN(name, cmp)				\
PN potion_vm_##name(Potion *P, PN a, PN b) {			\
  PN_CHECK_NUM(a);						\
  PN_CHECK_NUM(b);						\
  return PN_BOOL(PN_DBL(a) cmp PN_DBL(b));			\
}
POTION_VM_NUMCMP_FN(lt, <)
POTION_VM_NUMCMP_FN(lte, <=)
POTION_VM_NUMCMP_FN(gt, >)
POTION_VM_NUMCMP_FN(gte, >=)

#define PN_VM_CMP(cmp) reg[op.a] = cmp ? potion_vm_eq(P,  reg[op.a], reg[op.b]) \
                                       : potion_vm_neq(P, reg[op.a], reg[op.b]);

/* we need that for the jit, too large to be inlined there.
   Numbers compare by value: 1 == 1.0 */
PN potion_vm_eq(Potion *P, PN a, PN b) {
  if ((PN_IS_DBL(a) && PN_IS_NUM(b)) || (PN_IS_INT(a) && PN_IS_DBL(b))) {
    return PN_BOOL(PN_DBL(a) == PN_DBL(b));
  } else if (PN_IS_PTR(a)) {
    PN_QUICK_FWD(PN, a);
    return PN_BOOL(a == potion_fwd(b));
  } else {
    return PN_BOOL(a == b);
  }
}

PN potion_vm_neq(Potion *P, PN a, PN b) {
  if ((PN_IS_DBL(a) && PN_IS_NUM(b)) || (PN_IS_INT(a) && PN_IS_DBL(b))) {
    return PN_BOOL(PN_DBL(a) != PN_DBL(b));
  } else if (PN_IS_PTR(a)) {
    PN_QUICK_FWD(PN, a);
    return PN_BOOL(a != potion_fwd(b));
  } else {
    return PN_BOOL(a != b);
  }
}

PN potion_vm_cmp(Potion *P, PN a, PN b) {
  return potion_send(a, PN_cmp, b);
}

/* the argument count check of OP_CALL, also used by the arm jit */
PN potion_sig_check(Potion *P, struct PNClosure *cl, int arity, int numargs) {
  if (numargs > 0) {  //allow fun() to return the closure
    /* strdup the stringified name before formatting: potion_str_format allocates
     * between its two vsnprintf passes, and a GC there moves the fresh string */
    if (numargs < cl->minargs) {
      char *nm = strdup(AS_STR(cl));
      PN r = potion_error
	(P, (cl->minargs == arity
	     ? potion_str_format(P, "Not enough arguments to %s. Required %d, given %d",
				 nm, arity, numargs)
	     : potion_str_format(P, "Not enough arguments to %s. Required %d to %d, given %d",
				 nm, cl->minargs, arity, numargs)),
	 0, 0, 0);
      free(nm);
      return r;
    }
    if (numargs > arity) {
      char *nm = strdup(AS_STR(cl));
      PN r = potion_error
	(P, potion_str_format(P, "Too many arguments to %s. Allowed %d, given %d",
			      nm, arity, numargs), 0, 0, 0);
      free(nm);
      return r;
    }
  }
  return PN_NIL;
}

/* /r /l /u /v /p: the registers, locals, upvals, values and paths of the frame that is stopped */
static void dbg_show(Potion *P, const char *label, PN name, long i, PN v) {
  PN s = v ? potion_send(v, PN_string) : PN_NIL;
  printf("%s%ld", label, i);
  if (PN_IS_STR(name)) printf(" %s", PN_STR_PTR(name));
  printf(" = %s\n", !v ? "nil" : PN_IS_STR(s) ? PN_STR_PTR(s) : "?");
}
/* the frame is upvals | locals | self | registers */
static void dbg_frame_cmd(Potion *P, struct PNProto *f, PN *reg, char cmd) {
  PN *locals = reg - 1 - f->localsize, *upvals = locals - f->upvalsize;
  long i, n;
  switch (cmd) {
  case 'r':
    n = PN_INT(f->stack);
    for (i = 0; i < n; i++) dbg_show(P, "r", PN_NIL, i, reg[i]);
    break;
  case 'l':
    for (i = 0; i < (long)f->localsize; i++)
      dbg_show(P, "l", PN_TUPLE_AT(f->locals, i), i, PN_IS_REF(locals[i]) ? PN_DEREF(locals[i]) : locals[i]);
    if (!f->localsize) puts("no locals");
    break;
  case 'u':
    for (i = 0; i < (long)f->upvalsize; i++)
      dbg_show(P, "u", PN_TUPLE_AT(f->upvals, i), i, PN_IS_REF(upvals[i]) ? PN_DEREF(upvals[i]) : upvals[i]);
    if (!f->upvalsize) puts("no upvals");
    break;
  case 'v':
    n = (long)PN_TUPLE_LEN(f->values);
    for (i = 0; i < n; i++) dbg_show(P, "v", PN_NIL, i, PN_TUPLE_AT(f->values, i));
    if (!n) puts("no values");
    break;
  case 'p':
    n = (long)PN_TUPLE_LEN(f->paths);
    for (i = 0; i < n; i++) dbg_show(P, "p", PN_NIL, i, PN_TUPLE_AT(f->values, PN_INT(PN_TUPLE_AT(f->paths, i))));
    if (!n) puts("no paths");
    break;
  }
}

PN potion_debug(Potion *P, struct PNProto *f, PN self, PN_OP op, PN* reg, PN* stack) {
  if (PN_DEBUGGING(P)) {
    PN ast;
    //PN *upvals;
    //PN *locals;
    //PN *current = stack;
    //upvals = current;
    //locals = upvals + f->upvalsize;

    if (PN_IS_TUPLE(f->debugs) && op.b >= 0 && op.b < PN_TUPLE_LEN(f->debugs))
      ast = PN_TUPLE_AT(f->debugs, op.b);
    else
      ast = PN_NIL;
#ifndef DEBUG_IN_C
    // get AST from debug op
    DBG_t("\nEntering debug loop\n");
    DBG_vt("calling debug loop(src, proto)\n");
    PN flags = (PN)P->flags; P->flags = EXEC_VM; //turn off tracing,debugging,...
# ifdef DEBUG_PROTO_DEBUG_LOOP // This is the planned way to go.
    // debug.pn loaded, debug object in upvals, call the init and loop method on it
    PN debug = potion_message(P, self, PN_STR("debug")); // find debug object =>0
    if (!debug) return PN_NUM(0);
    PN loopmeth = potion_message(P, debug, PN_STR("loop"));
    PN code = potion_vm_proto(P, (PN)PN_CLOSURE_F(loopmeth), debug, ast, (PN)f);
# else
    // avoid the GC-unsafe parser, and there's no other way yet to inject
    // the current AST into the parser. (ast object?)
    // - expr (msg ("debug"), msg ("loop" list (expr (src), ...))
    PN code = (PN)PN_AST_(CODE,
      PN_TUP(PN_AST_(EXPR, PN_PUSH(PN_TUP(PN_AST_(MSG, PN_STR("debug"))),
	PN_AST2_(MSG, PN_STR("loop"),
	  PN_AST_(LIST, PN_PUSH(PN_TUP(PN_AST_(MSG, ast)), PN_AST_(MSG, (PN)f))))))));
    code = potion_send(code, PN_compile, (PN)f, PN_NIL);
    //locals = locals;
    code = potion_vm(P, code, P->lobby, PN_NIL, f->upvalsize, upvals);
# endif // DEBUG_PROTO_DEBUG_LOOP
    //locals = locals;
    P->flags = flags;
    if (code >= PN_NUM(5)) { // :q, :exit
      P->flags &= ~EXEC_DEBUG);
      if (code == PN_NUM(6)) // :exit
        exit(0);
    }
#else // DEBUG_IN_C This is a hack and will go away
    int loop = 1;
    //locals = locals;
    vPN(Source) t = (struct PNSource*)ast;
    if (dbg_over) { /* :n: skip the lines of the called functions */
      if ((long)(reg - stack) > dbg_over_depth && !(t && dbg_at_breakpoint(t->loc.lineno))) return PN_NUM(0);
      dbg_over = 0;
    }
    if (dbg_running) { /* :c, run until a breakpoint */
      if (!t || !dbg_at_breakpoint(t->loc.lineno)) return PN_NUM(0);
      dbg_running = 0;
      printf("breakpoint at line %d\n", t->loc.lineno);
    }
    if (t) {
      if (t->line) {
	PN fn = PN_TUPLE_AT(pn_filenames, t->loc.fileno);
	if (fn) printf("(%s:%d):\t%s\n", PN_STR_PTR(fn), t->loc.lineno, PN_STR_PTR(t->line));
	else    printf("(:%d):\t%s\n", t->loc.lineno, PN_STR_PTR(t->line));
      }
      while (loop) {
	PN str = pn_readline(P, self, self, PN_STRN("> ", 2));
	if (str && potion_cp_strlen_utf8(PN_STR_PTR(str)) > 1
	    && PN_STR_PTR(str)[0] == ':')
	{
	  if (str == PN_STR(":c") || str == PN_STR(":cont")) { dbg_running = 1; break; }
	  else if (str == PN_STR(":n") || str == PN_STR(":next")) { dbg_over = 1; dbg_over_depth = (long)(reg - stack); break; }
	  else if (str == PN_STR(":s") || str == PN_STR(":step")) { break; }
	  else if (str == PN_STR(":q"))    { P->flags -= EXEC_DEBUG; break; }
	  else if (str == PN_STR(":exit")) { exit(0); }
	  else if (str == PN_STR(":h"))    {
	    printf("c readline debugger (no lexical env yet)\n"
		   ":q      quit debugger and continue\n"
		   ":exit   quit debugger and exit\n"
		   ":c :cont  continue to the next breakpoint\n"
		   ":n :next  next line of this function (steps over calls)\n"
		   ":s :step  step to the next line, also into calls (also <enter>)\n"
		   ":b N    set a breakpoint at line N,  :B N delete it,  :bl list them\n"
		   ":subs   list the subs,  :classes list the classes,  :methods CLASS list its methods\n"
		   "/r      registers of this frame\n"
		   "/l      locals (name = value)\n"
		   "/u      upvals (captured variables)\n"
		   "/v      values (constants of this function)\n"
		   "/p      paths\n"
		   "expr    eval expr\n");
	  }
	  else if (!potion_debug_cmd(P, PN_STR_PTR(str))) {
	    printf("unknown command, :h for help\n");
	  }
	}
	else if (str && PN_STR_LEN(str) == 2 && PN_STR_PTR(str)[0] == '/' && strchr("rluvp", PN_STR_PTR(str)[1])) {
	  dbg_frame_cmd(P, f, reg, PN_STR_PTR(str)[1]);
	}
	else if (str && str != PN_STR("")) {
	  PN flags = (PN)P->flags; P->flags = (Potion_Flags)EXEC_VM;
#if 0
          vPN(Closure) cl;
          vPN(Tuple) sig;
          vPN(Tuple) regs;
          int i;
          PN_F debug_fn;
          PN_SIZE pos;
          PN oldsig = f->sig;
#endif
	  PN code = potion_parse(P, potion_send(str, PN_STR("bytes")), "-d");
	  if (PN_TYPE(code) == PN_TERROR)
	    printf("%s", AS_STR(code)); /* a syntax error: the debugger goes on */
	  else {
	    code = potion_send(code, PN_compile, (PN)f, PN_NIL);
	    printf("%s\n", AS_STR(potion_run(P, code, P->flags)));
	  }
#if 0
          /* TODO cannot access the current upvals, regs, locals, values, paths yet */
	  sig  = (struct PNTuple *) potion_tuple_with_size(P, 5);
          PN_TUPLE_AT(sig, 0) = PN_STR("r"); //regs
          PN_TUPLE_AT(sig, 1) = PN_STR("l"); //locals
          PN_TUPLE_AT(sig, 2) = PN_STR("u"); //upvals
          PN_TUPLE_AT(sig, 3) = PN_STR("v"); //values
          PN_TUPLE_AT(sig, 4) = PN_STR("p"); //paths
          cl = (struct PNClosure *)potion_closure_new(P, (PN_F)potion_vm_proto, (PN)sig,
                                                      PN_TUPLE_LEN(f->upvals) + 6);
          cl->data[0] = (PN)f;
          pos = 0;
          PN_TUPLE_COUNT(f->upvals, i, {
              pos++;
              op = PN_OP_AT(f->asmb, pos);
              if (op.code == OP_GETUPVAL) {
                cl->data[i+1] = upvals[op.b];
              } else if (op.code == OP_GETLOCAL) {
                cl->data[i+1] = locals[op.b] = (PN)potion_ref(P, locals[op.b]);
              } else {
                fprintf(stderr, "** missing an upval to proto %p\n", (void *)f);
              }
          });
          regs = (struct PNTuple *) potion_tuple_with_size(P, PN_INT(f->stack));
          for (i=0; i < PN_INT(f->stack); i++) { regs->set[i] = reg[i]; }
          debug_fn = PN_CLOSURE_F(cl);
          printf("%s\n", AS_STR(debug_fn(P, (PN)cl, code /*, regs, f->locals,
                                         f->upvals, f->values, f->paths */)));
          f->sig = oldsig;
#endif
	  P->flags = flags;
	}
	else loop=0;
      }
    }
#endif // DEBUG_IN_C
  }
  return PN_NUM(0);
}

/** the bytecode run-loop */
PN potion_vm(Potion *P, PN proto, PN self, PN vargs, PN_SIZE upc, PN *upargs) {
  vPN(Proto) f = (struct PNProto *)proto;
  if (f->cfunc) return potion_c_run(P, proto, self, vargs, upc, upargs);

  // these variables persist as we jump around. TODO: static PN (auto-zeroed)
  PN stack[STACK_MAX];
  PN val = PN_NIL;

  // these variables change from proto to proto
  // current = upvals | locals | self | reg
  PN_SIZE pos = 0;
  PN *args = NULL, *upvals, *locals, *reg;
  PN *current = stack;

#ifdef DEBUG_IN_C
  if (PN_DEBUGGING(P)) {
    pn_readline = (PN (*)(Potion *, PN, PN, PN))dlsym(RTLD_DEFAULT, "pn_readline");
    if (!pn_readline) {
#ifndef SANDBOX
      void *handle = potion_dlopen_find(P, "readline");
      if (!handle) potion_fatal("readline library not loaded");
      pn_readline = (PN (*)(Potion *, PN, PN, PN))dlsym(handle, "pn_readline");
#endif
      if (!pn_readline) potion_fatal("pn_readline function not loaded");
    }
    DBG_t("\nEntering c debug mode");
    printf("\nc debug (:h for help, <enter> for continue)\n");
  }
#endif

  if (vargs != PN_NIL) args = PN_GET_TUPLE(vargs)->set;
  memset((void*)stack, 0, STACK_MAX*sizeof(PN));
  DBG_t("-- run-time --\n");

reentry:
  if (current - stack >= STACK_MAX) { // 4096
    potion_fatal("Out of stack, all registers used up!");
  }

  upvals = current;
  locals = upvals + f->upvalsize;
  reg = locals + f->localsize + 1;

  if (pos == 0) {
    reg[-1] = reg[0] = self;
    /* a reused stack frame holds the previous call's values: locals start as nil */
    if (f->localsize)
      memset((void*)locals, 0, sizeof(PN) * f->localsize);
    if (upc > 0 && upargs != NULL) {
      PN_SIZE i;
      for (i = 0; i < upc; i++) {
        upvals[i] = upargs[i];
      }
    }
    if (args != NULL && PN_IS_TUPLE(f->sig)) {
      /* one pass over the sig: its names are the strings that do not follow a
       * ':' default marker. (Asking potion_sig_arity/potion_sig_name_at per
       * argument was quadratic and allocating.) */
      struct PNTuple * volatile sg = (struct PNTuple *)potion_fwd(f->sig);
      long argx = 0;
      PN_SIZE i;
      for (i = 0; i < sg->len; i++) {
        PN s = (PN)sg->set[i];
        PN_SIZE num;
        if (!PN_IS_STR(s) || (i > 0 && (PN)sg->set[i-1] == PN_NUM(':')))
          continue;
        num = PN_GET(f->locals, s);
        if (num != PN_NONE)
          locals[num] = args[argx];
        argx++;
      }
    }
  }

  PN_SIZE len = PN_OP_LEN(f->asmb);
  while (pos < len) {
    PN_OP op = PN_OP_AT(f->asmb, pos);
    DBG_t("[%2d] %-8s %d ", pos+1, potion_ops[op.code].name, op.a);
#ifdef DEBUG
    if (P->flags & DEBUG_TRACE) {
      if (potion_ops[op.code].args > 1)
	fprintf(stderr, "%d", op.b);
      if (op.code == OP_DEBUG) fprintf(stderr, "\n");
    }
#endif

// computed goto jmptable instead of switch does not check boundaries, ~3-11% faster
#ifdef CGOTO
#define L(op) L_##op

    static void *jmptbl[] = {
      &&L(NONE), &&L(MOVE), &&L(LOADK), &&L(LOADPN), &&L(SELF), &&L(NEWTUPLE),
      &&L(GETTUPLE), &&L(SETTUPLE), &&L(GETLOCAL), &&L(SETLOCAL), &&L(GETUPVAL),
      &&L(SETUPVAL), &&L(GLOBAL), &&L(GETTABLE), &&L(SETTABLE), &&L(NEWLICK),
      &&L(GETPATH), &&L(SETPATH), &&L(ADD), &&L(SUB), &&L(MULT), &&L(DIV), &&L(REM),
      &&L(POW), &&L(NOT), &&L(CMP), &&L(EQ), &&L(NEQ), &&L(LT), &&L(LTE), &&L(GT),
      &&L(GTE), &&L(BITN), &&L(BITL), &&L(BITR), &&L(DEF), &&L(BIND), &&L(MSG), &&L(JMP),
      &&L(TEST), &&L(TESTJMP), &&L(NOTJMP), &&L(NAMED), &&L(CALL), &&L(CALLSET),
      &&L(TAILCALL), &&L(RETURN), &&L(PROTO), &&L(CLASS), &&L_DEBUG
    };

#define SWITCH_START(op) goto *jmptbl[op.code];
#define CASE(op, block) L(op): { block; } goto L_end;
#define SWITCH_END      L_end: ;
#else
#define SWITCH_START(op) switch (op.code) {
#define CASE(op, block) case OP_##op: block; break;
#define SWITCH_END       }
#endif

    SWITCH_START(op)
      CASE(MOVE,   reg[op.a] = reg[op.b] )
      CASE(LOADK,  reg[op.a] = PN_TUPLE_AT(f->values, op.b) )
      CASE(LOADPN, reg[op.a] = (PN)op.b )
      CASE(SELF,   reg[op.a] = reg[-1] )
      CASE(GETLOCAL,
        if (PN_IS_REF(locals[op.b])) {
	  DBG_vt(";  deref locals %d\n", op.b);
          reg[op.a] = PN_DEREF(locals[op.b]);
        } else {
          reg[op.a] = locals[op.b];
	}
      )
      CASE(SETLOCAL,
        if (PN_IS_REF(locals[op.b])) {
	  DBG_vt(";  deref locals %d\n", op.b);
          PN_DEREF(locals[op.b]) = reg[op.a];
          PN_TOUCH(locals[op.b]);
        } else
          locals[op.b] = reg[op.a]
      )
      CASE(GETUPVAL, reg[op.a] = PN_DEREF(upvals[op.b]) )
      CASE(SETUPVAL,
           PN_DEREF(upvals[op.b]) = reg[op.a];
           PN_TOUCH(upvals[op.b])
      )
      CASE(GLOBAL,
           potion_define_global(P, reg[op.a], reg[op.b]);
           reg[op.a] = reg[op.b])
      CASE(NEWTUPLE,
           reg[op.a] = PN_TUP0())
      CASE(GETTUPLE, { /* fast unsafe version, not bound checked */
          vPN(Tuple) tpl = (vPN(Tuple))potion_fwd(reg[op.a]);
          DBG_CHECK_TUPLE(tpl);
          long i = op.b & ASM_TPL_IMM ? PN_INT(reg[op.b - ASM_TPL_IMM]) : op.b;
          reg[op.a] =  PN_TUPLE_AT(tpl, i);
      })
      CASE(SETTUPLE,
           reg[op.a] = PN_PUSH(reg[op.a], reg[op.b]))
      CASE(GETTABLE,
           reg[op.a] = potion_table_at(P, PN_NIL, reg[op.a], reg[op.b]))
      CASE(SETTABLE,
           potion_table_set(P, reg[op.a], reg[op.a + 1], reg[op.b]))
      CASE(NEWLICK, {
          PN attr = op.b > op.a ? reg[op.a + 1] : PN_NIL;
          PN inner = op.b > op.a + 1 ? reg[op.b] : PN_NIL;
          reg[op.a] = potion_lick(P, reg[op.a], attr, inner);
      })
      CASE(GETPATH,
           reg[op.a] = potion_obj_get(P, PN_NIL, reg[op.a], reg[op.b]))
      CASE(SETPATH,
           potion_obj_set(P, PN_NIL, reg[op.a], reg[op.a + 1], reg[op.b]))
      CASE(ADD, PN_VM_MATH3(add, +, add))
      CASE(SUB, PN_VM_MATH3(sub, -, sub))
      CASE(MULT,PN_VM_MATH3(mult, *, mul))
      CASE(DIV, reg[op.a] = potion_div(P, reg[op.a], reg[op.b]))
      CASE(REM, reg[op.a] = potion_rem(P, reg[op.a], reg[op.b]))
      CASE(POW, reg[op.a] = potion_pow(P, reg[op.a], reg[op.b]))
#ifdef P2
      CASE(NOT, reg[op.a] = PN_ZERO == reg[op.a] ? PN_TRUE : PN_BOOL(!PN_TEST(reg[op.a])))
#else
      CASE(NOT, reg[op.a] = PN_BOOL(!PN_TEST(reg[op.a])))
#endif
      CASE(CMP, reg[op.a] = potion_vm_cmp(P, reg[op.a], reg[op.b]))
      CASE(NEQ,
           DBG_t("\t; %s!=%s", STRINGIFY(reg[op.a]), STRINGIFY(reg[op.b]));
	   PN_VM_CMP(0))
      CASE(EQ,
           DBG_t("\t; %s==%s", STRINGIFY(reg[op.a]), STRINGIFY(reg[op.b]));
	   PN_VM_CMP(1))
      CASE(LT,
           DBG_t("\t; %s<%s", STRINGIFY(reg[op.a]), STRINGIFY(reg[op.b]));
	   PN_VM_NUMCMP(<, potion_vm_lt))
      CASE(LTE,
	   DBG_t("\t; %s<=%s", STRINGIFY(reg[op.a]), STRINGIFY(reg[op.b]));
	   PN_VM_NUMCMP(<=, potion_vm_lte))
      CASE(GT,
	   DBG_t("\t; %s>%s", STRINGIFY(reg[op.a]), STRINGIFY(reg[op.b]));
	   PN_VM_NUMCMP(>, potion_vm_gt))
      CASE(GTE,
	   DBG_t("\t; %s>=%s", STRINGIFY(reg[op.a]), STRINGIFY(reg[op.b]));
	   PN_VM_NUMCMP(>=, potion_vm_gte))
      CASE(BITN,
	   reg[op.a] = PN_IS_INT(reg[op.b]) ? PN_NUM(~PN_INT(reg[op.b])) : potion_obj_bitn(P, reg[op.b]))
      CASE(BITL, PN_VM_MATH2(bitl, <<))
      CASE(BITR, PN_VM_MATH2(bitr, >>))
      CASE(DEF,
	   reg[op.a] = potion_def_method(P, PN_NIL, reg[op.a], reg[op.a + 1], reg[op.b]))
      CASE(BIND,
	   reg[op.a] = potion_bind(P, reg[op.b], reg[op.a]))
      CASE(MSG,
	   reg[op.a] = potion_message(P, reg[op.b], reg[op.a]))
      CASE(JMP,
	   pos += op.a)
      CASE(TEST,
	   reg[op.a] = PN_BOOL(PN_TEST(reg[op.a])))
      CASE(TESTJMP,
	   if (PN_TEST(reg[op.a])) pos += op.b)
      CASE(NOTJMP,
	   if (!PN_TEST(reg[op.a])) pos += op.b)
      CASE(NAMED,  {
        int x = potion_sig_find(P, reg[op.a], reg[op.b - 1]);
        if (x >= 0) reg[op.a + x + 2] = reg[op.b];
        else potion_fatal("named parameter not found in signature");
        DBG_t("\t; %s=%s at %d", STRINGIFY(reg[op.b-1]), STRINGIFY(reg[op.b]), x);
	})
      CASE(CALL,  /* R[a]( R[a+1],...,R[a+b-1] ) */
        switch (PN_TYPE(reg[op.a])) {
          case PN_TVTABLE:
	    DBG_vt(" VTABLE\n");
            reg[op.a + 1] = potion_object_new(P, PN_NIL, reg[op.a]);
            reg[op.a] = ((struct PNVtable *)reg[op.a])->ctor;
          case PN_TCLOSURE:
	  {
	    vPN(Closure) cl = PN_CLOSURE(reg[op.a]);
	    int i;
	    PN sig = cl->sig;
	    int numargs = op.b - op.a - 1;
            if (cl->method != (PN_F)potion_vm_proto) { //call into a lib or jit or ffi
	      //DBG_vt(" ext");
              if (PN_IS_TUPLE(sig)) {
		int arity = cl->arity;
		PN err = potion_sig_check(P, cl, arity, numargs);
		if (err) return err;
                sig_defaults((struct PNTuple *)potion_fwd(sig), numargs, arity, &reg[op.a + 2]);
                if (numargs < arity) op.b += arity - numargs;
              }
              reg[op.a] = potion_call(P, reg[op.a], op.b - op.a, reg + op.a + 1);
            } else if (((reg - stack) + PN_INT(f->stack) + f->upvalsize + f->localsize + 8) >= STACK_MAX) {
	      DBG_vt(" >stack");
              PN argt = potion_tuple_with_size(P, (op.b - op.a) - 1);
              for (i = 2; i < op.b - op.a; i++)
                PN_TUPLE_AT(argt, i - 2) = reg[op.a + i];
              reg[op.a] = potion_vm(P, cl->data[0], reg[op.a + 1], argt,
                cl->extra - 1, &cl->data[1]);
            } else {
	      DBG_vt(" stack");
              self = reg[op.a + 1];
              args = &reg[op.a + 2];
              if (PN_IS_TUPLE(sig)) {
		int arity = cl->arity;
		PN err = potion_sig_check(P, cl, arity, numargs);
		if (err) return err;
                sig_defaults((struct PNTuple *)potion_fwd(sig), numargs, arity, &reg[op.a + 2]);
                if (numargs < arity) op.b += arity - numargs;
              }
              upc = cl->extra - 1;
              upargs = &cl->data[1];
              {
                /* The callee frame must start above the argument registers
                 * (including the filled-in defaults), which can lie beyond
                 * f->stack. f->stack itself is NOT grown (it used to be, per
                 * default and per call, and RETURN recomputed the caller's frame
                 * base from it: recursion read a garbage frame); the caller's
                 * reg base is saved in the frame instead. */
                long need = PN_INT(f->stack);
                if (PN_IS_TUPLE(sig) && need < op.a + cl->arity + 2) need = op.a + cl->arity + 2;
                if (need < op.b + 2) need = op.b + 2;
                current = reg + need + 3;
                current[-3] = (PN)reg;
              }
              current[-2] = (PN)f;
              current[-1] = (PN)pos;

              f = PN_PROTO(cl->data[0]);
              pos = 0;
	      DBG_t("\t; %s\n", STRINGIFY(reg[op.a]));
              goto reentry;
            }
	  }
          break;

          default: {
            reg[op.a + 1] = reg[op.a];
            reg[op.a] = potion_obj_get_call(P, reg[op.a]);
            if (PN_IS_CLOSURE(reg[op.a])) {
	      //DBG_vt(" def");
              reg[op.a] = potion_call(P, reg[op.a], op.b - op.a, &reg[op.a + 1]);
	    }
	    DBG_t("\t; %s\n", STRINGIFY(reg[op.a]));
          }
          break;
        })
      CASE(CALLSET,
	   reg[op.a] = potion_obj_get_callset(P, reg[op.b]))
      CASE(TAILCALL,
	   potion_fatal("OP_TAILCALL not implemented"))
      CASE(NONE, )     // ignored
      CASE(RETURN,
        if (current != stack) {
          val = reg[op.a];

          f = PN_PROTO(current[-2]);
          pos = (PN_SIZE)current[-1];
          op = PN_OP_AT(f->asmb, pos);

          reg = (PN *)current[-3];
          current = reg - (f->localsize + f->upvalsize + 1);
          reg[op.a] = val;
          pos++;
	  DBG_t("\t; %s\n", STRINGIFY(val));
          goto reentry;
        } else {
          reg[0] = reg[op.a];
	  DBG_t("\t; %s\n", STRINGIFY(reg[op.a]));
          goto done;
        }
      )
      CASE(PROTO, { /* define a method */
        vPN(Closure) cl;
        unsigned areg = op.a;
        proto = PN_TUPLE_AT(f->protos, op.b);
        cl = (struct PNClosure *)potion_closure_new(P, (PN_F)potion_vm_proto,
          PN_PROTO(proto)->sig, PN_TUPLE_LEN(PN_PROTO(proto)->upvals) + 1);
        cl->data[0] = proto;
        PN_TOUCH(cl);
        PN_TUPLE_COUNT(PN_PROTO(proto)->upvals, i, {
          pos++;
          op = PN_OP_AT(f->asmb, pos);
          if (op.code == OP_GETUPVAL) {
            cl->data[i+1] = upvals[op.b];
          } else if (op.code == OP_GETLOCAL) {
            PN rf = (PN)potion_ref(P, locals[op.b]); /* allocates: cl may have been promoted meanwhile */
            cl->data[i+1] = locals[op.b] = rf;
          } else {
            fprintf(stderr, "** missing an upval to proto %p\n", (void *)proto);
          }
          PN_TOUCH(cl); /* cl may be old, its upval boxes young */
        });
        reg[areg] = (PN)cl;
      })
      CASE(CLASS, reg[op.a] = potion_vm_class(P, reg[op.b], reg[op.a]))
#ifdef CGOTO
      L_DEBUG:
#else
      case OP_DEBUG: 
#endif
        potion_debug(P, f, self, op, reg, stack);

    SWITCH_END

#ifdef DEBUG
    if (P->flags & DEBUG_TRACE) {
      if (op.code == OP_JMP || op.code == OP_NOTJMP || op.code == OP_TESTJMP ||
	  op.code == OP_NAMED)
	fprintf(stderr, "\n");
      else
	fprintf(stderr, "\t; %s\n", STRINGIFY(reg[op.a]));
    }
#endif
    pos++;
  }

done:
  val = reg[0];
  return val;
}
