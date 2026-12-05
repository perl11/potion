/**\file vm-x86.c
the x86 and x86_64 jit.
\see core/vm.c and doc/INTERNALS.md

(c) 2008 why the lucky stiff, the freelance professor
(c) 2013-2015 perl11 org */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stddef.h>
#include "potion.h"
#include "internal.h"
#include "opcodes.h"
#include "asm.h"
#include "khash.h"
#include "table.h"

#define RBP(x)   (0x100 - ((x + 1) * sizeof(PN)))
#define RBPN(x)  (- (int)((x + 1) * sizeof(PN)))
#define RBPI(x)  (0x100 - ((x + 1) * sizeof(int)))
// modrm of `cmp $imm32, %reg` for the first C argument of the generated lookup stubs
// (mcache, ivars): %edx/%edi (SysV), %ecx (Win64)
#ifdef _WIN64
# define X86_CMP_ARG0 0xF9
#else
# define X86_CMP_ARG0 X86C(0xFA,0xFF, 0,0)
#endif

#if PN_SIZE_T != 8
#define X86_PRE_T 0
#define X86_PRE()
#define X86_POST()
#define X86C(op32, op64, n, reg) op32+((reg)>15?(n)*3:0)
#ifdef DEBUG
# define ASM_MOV_EBP(op, reg)				\
  if (reg > 31) {					\
    DBG_v("; reg %d > 31, op 0x%x\n", (int)reg, op);	\
    ASM((op)+0x40); ASMI(RBPN(reg)); }			\
  else { ASM(op); ASM(RBP(reg)); }
#else
# define ASM_MOV_EBP(op, reg) /* 2,5 */			\
  if (reg > 31) { ASM((op)+0x40); ASMI(RBPN(reg)); }	\
  else { ASM(op); ASM(RBP(reg)); }
#endif
#else
#define X86_PRE_T 1
#define X86_PRE()  ASM(0x48)
#define X86_POST() ASM(0x48); ASM(0x98)
#define X86C(op32, op64, n, reg) op64+((reg)>31?(n)*3:0)
# ifdef DEBUG
# define ASM_MOV_EBP(op, reg)				\
  if (reg > 15) {					\
    DBG_v("; reg %d > 15, op 0x%x\n", (int)reg, op);	\
    ASM((op)+0x40); ASMI(RBPN(reg)); }		\
  else { ASM(op); ASM(RBP(reg)); }
# else
# define ASM_MOV_EBP(op, reg) /* 2,5 */		        \
  if (reg > 15) { ASM((op)+0x40); ASMI(RBPN(reg)); }	\
  else { ASM(op); ASM(RBP(reg)); }
# endif
#endif

#define X86_MOV_RBP(reg, x) X86_PRE(); ASM(reg); ASM_MOV_EBP(0x45,x)
#if PN_SIZE_T != 8
# define X86_MOVQ(reg, x)                       /* size = 7,10 */ \
        ASM(0xC7); ASM_MOV_EBP(0x45,reg)	/* movl -A(%rbp) */ \
        ASMI((PN)(x))
#else
# define X86_MOVQ(reg, x)                                       /* size = 14,17 */ \
        X86_PRE(); ASM(0xb8); ASMN((PN)(x)); 			/* movq x, %rax */ \
        X86_PRE(); ASM(0x89); ASM_MOV_EBP(0x45,reg)	       	/* movq %rax, -A(%rbp) */
#endif
#define TAG_PREP(tag)    tag = (*asmp)->len + 1
#define TAG_LABEL(tag)   (*asmp)->ptr[tag] = ((*asmp)->len - tag - 1)
#define TAG_JMPTO(tag)   TAG_LABEL(tag)
// cond jump fwd to tag, fill with TAG_JMPTO
#define TAG_JMPF(insn, tag)                                   \
        TAG_PREP(tag);                                        \
        ASM(insn);                                            \
        ASM(0);                                               \
// cond jump fwd wide to tag, fill with TAG_JMPTOW
#if PN_SIZE_T == 8
#define TAG_JMPFW(insn, tag)                                  \
        ASM(0x0f); ASM(insn);                                 \
        TAG_PREP4(tag); ASMI(0);
#define TAG_JMPTOW(tag) TAG_LABEL4(tag)
#else
#define TAG_JMPFW(insn, tag) TAG_JMPF(insn, tag)
#define TAG_JMPTOW(tag)      TAG_LABEL(tag)
#endif
// cond jump back to tag, mark with TAG_JMPTOB
#define TAG_JMPB(insn, tag)                                   \
        if (tag > (*asmp)->len) {                             \
          potion_fatal("jmp fw");                             \
        } else if ((*asmp)->len - tag > 127)  { /* jx long */ \
          ASM(0x0f);                                          \
          ASM(insn + 0x10);                                   \
          ASMI(tag - (*asmp)->len - 2);                       \
        } else { /* jx short */                               \
          ASM(insn);                                          \
          ASM(tag - (*asmp)->len - 2);                        \
        }
#define TAG_JMPTOB(tag)  tag = (*asmp)->len
#define TAG_PREP4(tag)   tag = (*asmp)->len
#define TAG_LABEL4(tag)  ({ int* ptr = (int*)((*asmp)->ptr + tag); \
                            *ptr = (*asmp)->len - tag - 4; })

// TODO refactor to use named TAGs
// TODO optimize into seperate int and dbl variants
// TODO check num type for the dbl case
// math binop for 2 numbers, int (inlined) or double (via call)
#define X86_MATH(two, dbl_func, ops) ({ \
        int dbl_a, dbl_a1, end_b;			\
        X86_MOV_RBP(0x8B, op.a); 					/* mov -A(%rbp) %eax */ \
        if (two) { X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55,op.b) }	/* mov -B(%rbp) %edx */	\
        ASM(0xF6); ASM(0xC0); ASM(0x01); 				/* test 0x1 %al */ \
        TAG_PREP(dbl_a); ASM(0x74); ASM(0); 				/* je [a] */ \
        if (two) { ASM(0xF6); ASM(0xC2); ASM(0x01); }			/* test 0x1 %dl */ \
        if (two) { TAG_PREP(dbl_a1); ASM(0x74); ASM(0); 		/* je [a] */ } \
        ops; /* add, sub, ... */ \
        TAG_PREP(end_b); ASM(0xEB); ASM(0); 				/* jmp [b] */ \
        TAG_LABEL(dbl_a); if (two) { TAG_LABEL(dbl_a1); }               \
        X86_ARGO(start - 3, 0); 				   /* [a]: mov &P  0(%esp) */ \
        X86_ARGO(op.a, 1);  					        /* mov &CL 1(%esp) */ \
        X86_ARGO(op.b, 2);  					        /* mov B   2(%esp) */ \
        X86_PRE(); ASM(0xB8); ASMN(dbl_func); 				/* mov &dbl_func %rax */ \
        ASM(0xFF); ASM(0xD0); 						/* callq %rax */ \
        TAG_LABEL(end_b); \
        X86_MOV_RBP(0x89, op.a) 				   /* [b]: mov -B(%rbp) %eax */ \
	  })
// cmp 2 numbers: lt/le/gt/ge. Both ints are compared inline (iop: jl, jle,
// jg, jge on the tagged words); anything else (doubles, nil/false/true,
// non-numbers) goes to the C helper `slowfn`, which numifies nil/false/true
// and handles doubles. The old inline SSE path read 8(%reg) for every
// non-int operand, which segfaulted on nil/true/false.
#define X86_NUMCMP(iop, slowfn)                                            \
        int slow_, slow2_, t1, e1, e2, e3, e4, e5;							\
        X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55,op.a)	/* mov -A(%rbp) %rdx */ \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        ASMS("\xA8\x01");		 		/* test $1, %al */ \
        TAG_PREP(slow_); ASM(0x74);ASM(0); 		/* je [slow] */ \
        ASMS("\xF6\xC2\x01");				/* test $1, %dl */ \
        TAG_PREP(slow2_); ASM(0x74);ASM(0);		/* je [slow] */ \
        X86_PRE(); ASM(0x39); ASM(0xC2);                /* cmp %rax, %rdx */ \
        TAG_PREP(t1); ASM(iop); ASM(0);	/* j? [true] */	\
        X86_MOVQ(op.a, PN_FALSE); 			/* -A(%rbp) = FALSE */ \
        TAG_PREP(e1); ASM(0xEB); ASM(0);	/* jmp [end] */ \
        TAG_LABEL(t1);					/* true: */ \
        X86_MOVQ(op.a, PN_TRUE);      			/* -A(%rbp) = TRUE */ \
        TAG_PREP(e2); ASM(0xEB); ASM(0);	/* jmp [end] */ \
        TAG_LABEL(slow_); TAG_LABEL(slow2_);		/* slow: */ \
        X86_ARGO(start - 3, 0); 			/* mov &P  0(%esp) */ \
        X86_ARGO(op.a, 1);  				/* mov A   1(%esp) */ \
        X86_ARGO(op.b, 2);  				/* mov B   2(%esp) */ \
        X86_PRE(); ASM(0xB8); ASMN(slowfn); 		/* mov &slowfn %rax */ \
        ASM(0xFF); ASM(0xD0); 				/* callq %rax */ \
        X86_MOV_RBP(0x89, op.a); 			/* mov %rax -A(%rbp) */ \
        /* a type error ends the function with the error, as in the VM (a while loop \
           over nil < 40 ran forever) */ \
        ASMS("\xA8\x01");		 		/* test $1, %al: an integer */ \
        TAG_PREP(e3); ASM(0x75); ASM(0);		/* jne [end] */ \
        X86_PRE(); ASMS("\xF7\xC0"); ASMI(PN_REF_MASK); /* test $~7, %rax: nil, bool */ \
        TAG_PREP(e4); ASM(0x74); ASM(0);		/* je [end] */ \
        ASM(0x81); ASM(0x38); ASMI(PN_TERROR);		/* cmpl $PN_TERROR, (%rax) */ \
        TAG_PREP(e5); ASM(0x75); ASM(0);		/* jne [end] */ \
        ASM(0xC9); ASM(0xC3);				/* leave; ret */ \
        TAG_LABEL(e1); TAG_LABEL(e2); TAG_LABEL(e3); TAG_LABEL(e4); TAG_LABEL(e5);

#if 0
// eq/neq: cmp 2 atoms. cmp the dbl value if both are double or the immediate words.
void x86_cmp(Potion *P, PNAsm * volatile * asmp, PN_OP op, unsigned char iop, unsigned char nop) {
        int l23,l2,l5,l7,l8,l9,l12,l14,l16,l24,_end,_end1;
        X86_MOV_RBP(0x8B, op.a); 			/* mov -A(%rbp) %rax */ \
        ASMS("\xA8\x01");		 		/* testb $1, %al */ \
        TAG_JMPF(0x74, l23); 				/* je l23 */  \
      TAG_JMPTOB(l2);                                                 \
        X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55,op.a)	/* mov -A(%rbp) %rdx */ \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        X86_PRE(); ASM(0x39); ASM(0xC2);                /* cmpq %rax, %rdx */ \
        TAG_JMPF(0x74, l12); 				/* je l12 */    \
      TAG_JMPTOB(l9);                                                   \
        X86_MOVQ(op.a, PN_FALSE); 			/* movl FALSE, -A(%rbp) */ \
        TAG_PREP(_end); ASM(0xE9); ASMI(0);		/* jmp [_end] */ \
      TAG_JMPTO(l23);                                                    \
        X86_MOV_RBP(0x8B, op.a); 			/* mov -A(%rbp) %rax */ \
        X86_PRE(); ASM(0xa9), ASMI(-8);		        /* testq $-8, %rax */ \
        TAG_JMPB(0x74, l2); 				/* je l2 */    \
        X86_MOV_RBP(0x8B, op.a); 			/* mov -A(%rbp) %rax */ \
        ASMS("\x83\x38\xfe");                           /* cmpl $-2, (%rax) (is_ptr?) */ \
        TAG_JMPF(0x75, l14); 				/* jne l14 */  \
        X86_PRE();ASMS("\x8b\x40");ASM(PN_SIZE_T);	/* movl	8(%rax), %rax */ \
      TAG_JMPTO(l14);                                                  \
	ASMS("\x8b\x00"					/* movl	(%rax), %eax */ \
             "\x83\xe0\xfd"				/* andl $-0x3, %eax */ \
             "\x3d\x01\x00\x25\x00");      		/* cmpl	$0x250001, %eax */ \
        TAG_JMPB(0x75, l2); 				/* jne l2 */     \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        ASMS("\xA8\x01");		 		/* testb $1, %al */ \
        TAG_JMPB(0x75, l2); 				/* jne l2 */     \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        X86_PRE(); ASM(0xa9), ASMI(-8);		        /* testq $-8, %rax */ \
        TAG_JMPB(0x74, l2); 				/* je l2 */    \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        ASMS("\x83\x38\xfe");                           /* cmpl $-2, (%rax) (is_ptr?) */ \
        TAG_JMPF(0x75, l16); 				/* jne l16 */  \
        X86_PRE();ASMS("\x8b\x40");ASM(PN_SIZE_T);	/* movl	8(%rax), %rax */ \
      TAG_JMPTO(l16);                                                  \
	ASMS("\x8b\x00"					/* movl	(%rax), %eax */ \
             "\x83\xe0\xfd"				/* andl $-0x3, %eax */ \
             "\x3d\x01\x00\x25\x00");      		/* cmpl	$0x250001, %eax */ \
        TAG_JMPB(0x75, l2); 				/* jne l2 */     \
        X86_MOV_RBP(0x8B, op.a); 			/* mov -A(%rbp) %rax */ \
        ASMS("\xA8\x01");		 		/* testb $1, %al */ \
        X86_MOV_RBP(0x8B, op.a); 			/* mov -A(%rbp) %rax */ \
        TAG_JMPF(0x74, l5); 				/* je l5 */  \
        ASMS("\x66\x0f\xef\xc9");                       /* pxor %xmm1, %xmm1 */ \
        X86_PRE();ASMS("\xd1\xf8");			/* sarq %rax */ \
	ASM(0xF2);X86_PRE();ASMS("\x0f\x2a\xc8");	/* cvtsi2sd %rax, %xmm1 [a] */ \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        ASMS("\xA8\x01");		 		/* testb $1, %al */ \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        TAG_JMPF(0x74, l7); 				/* je l7 */  \
      TAG_JMPTOB(l24);                                                \
        ASMS("\x66\x0f\xef\xc0");                       /* pxor %xmm0, %xmm0 */ \
        X86_PRE();ASMS("\xd1\xf8");			/* sarq %rax */ \
	ASM(0xF2);X86_PRE();ASMS("\x0f\x2a\xc0");	/* cvtsi2sd %rax, %xmm0 [b] */ \
      TAG_JMPTOB(l8);                                                \
        ASMS("\x66\x0f\x2e\xc8");			/* ucomisd xmm0, xmm1; */ \
        TAG_JMPB(0x7a, l9);  		                /* jp [ret_false] # wide */ \
        TAG_JMPB(nop, l9);                              /* jne [ret_false] # wide (negated iop) */ \
      TAG_JMPTO(l12); /* true */                                        \
        X86_MOVQ(op.a, PN_TRUE);      			/* true: -A(%rbp) = TRUE */ \
        TAG_PREP(_end1); ASM(0xEB); ASM(0);		/* jmp [_end] */ \
      TAG_JMPTO(l5);                                                    \
        ASMS("\xf2\x0f\x10\x48\x08");  			/* movsd 0x8(%rax), %xmm1 */ \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        ASMS("\xA8\x01");		 		/* testb $1, %al */ \
        X86_MOV_RBP(0x8B, op.b); 			/* mov -B(%rbp) %rax */ \
        TAG_JMPB(0x75, l24); 				/* je l24 */  \
      TAG_JMPTO(l7);                                                    \
        ASMS("\xf2\x0f\x10\x40\x08");  			/* movsd 0x8(%rax), %xmm0 */ \
        TAG_JMPB(0xeb, l8); 			        /* jmp l8 */    \
      TAG_JMPTOW(_end); TAG_JMPTO(_end1);
}
#endif

#define X86_ARGO(regn, argn) potion_x86_c_arg(P, asmp, 1, regn, argn)
#define X86_ARGO_IMM(regn, argn) potion_x86_c_arg(P, asmp, 2, regn, argn)
#define X86_ARGI(regn, argn) potion_x86_c_arg(P, asmp, 0, regn, argn)
#define TAG_JMP(jpos) \
        ASM(0xE9); \
        if ((int)jpos >= (int)pos) { \
          jmps[*jmpc].from = asmp[0]->len; \
          ASMI(0); \
          jmps[*jmpc].to = jpos + 1; \
          *jmpc = *jmpc + 1; \
        } else if ((int)jpos < (int)pos) { \
          ASMI(offs[jpos + 1] - ((asmp[0]->len) + 4)); \
        } else { \
          ASMI(0); \
        }

// ASM(0xcc); int3 trap: __asm__("int3");
#define X86_DEBUG() \
  X86_PRE(); ASM(0xB8); ASMN(potion_x86_debug); \
  ASM(0xFF); ASM(0xD0)

// TODO: finish jit backtraces using this
void potion_x86_debug() {
  Potion *P;
  int n = 0;
  _PN rax, rcx, rdx, *rbp, *sp;

#if POTION_X86 == POTION_JIT_TARGET
#if PN_SIZE_T != 8
  __asm__ ("mov %%eax, %0;"
           :"=r"(rax));
  __asm__ ("mov %%ecx, %0;"
           :"=r"(rcx));
  __asm__ ("mov %%edx, %0;"
           :"=r"(rdx));
  __asm__ ("mov %%ebp, %0;"
           :"=r"(sp));
#else
  __asm__ ("mov %%rax, %0;"
           :"=r"(rax));
  __asm__ ("mov %%rcx, %0;"
           :"=r"(rcx));
  __asm__ ("mov %%rdx, %0;"
           :"=r"(rdx));
  __asm__ ("mov %%rbp, %0;"
           :"=r"(sp));
#endif
  printf("RAX = 0x%" PRIxPTR " (0x%x)\n", rax, potion_type(rax));
  printf("RCX = 0x%" PRIxPTR " (0x%x)\n", rcx, potion_type(rcx));
  printf("RDX = 0x%" PRIxPTR " (0x%x)\n", rdx, potion_type(rdx));
#endif

  P = (Potion *)sp[2];
  printf("Potion: %p (%p)\n", P, &P);

again:
  n = 0;
  rbp = (_PN *)*sp;
  if (rbp > sp - 2 && sp[2] == (PN)P) {
    printf("RBP = 0x%" PRIxPTR " (0x%" PRIxPTR "), SP = 0x%" PRIxPTR "\n", (_PN)rbp, *rbp, (_PN)sp);
    while (sp < rbp) {
      printf("STACK[%d] = 0x%" PRIxPTR " (0x%x)\n", n++, *sp, PN_TYPE(*sp));
      sp++;
    }
    goto again;
  }
}

/** mimick c calling convention
  \see http://en.wikipedia.org/wiki/X86_calling_conventions
  \param asmp: jit buffer
  \param out: 1 out-param only, 2 out+immediate, 0 in-param also
  \param regn: value (usually indirect stack ptr, relative to ebp)
  \param argn: argument index (0-5 in regs on 64bit) */
static void potion_x86_c_arg(Potion *P, PNAsm * volatile *asmp, int out, int regn, int argn) {
    // need to address -(x)%ebp: max regn=29/14
    // assert(((regn + 1) * sizeof(PN)) < 0x7f);
#if PN_SIZE_T != 8
    // IA-32 cdecl ABI, non-microsoft only. TODO: win32 stdcall for the w32api ffi
    if (argn == 0) {
      // OPT: the first argument is always (Potion *)
      if (!out) {
	ASM(0x8b); ASM(0x55); ASM(2 * sizeof(PN));	//mov argn(%ebp), %edx
	ASMS("\x89\x14\x24");				//mov %edx, (%esp)
      }
    }
    else {
      if (out == 2) {
	ASM(0xc7); ASM(0x44); ASM(0x24); ASM(argn * sizeof(PN)); ASMI(regn); //mov $regn, argn(%esp)
      } else if (out) {
	ASM(0x8b); ASM_MOV_EBP(0x55,regn) 			//mov -0x8(%ebp), %edx
      }
      if (!out) argn += 2;
      if (out == 1) {
	ASMS("\x89\x54\x24"); ASM(argn * sizeof(PN));//mov %edx, argn(%esp)
      } else if (!out) {
	ASM(0x8b); ASM(0x55); ASM(argn * sizeof(PN));		//mov argn(%ebp), %edx
      }
      if (!out) {
	ASM(0x89); ASM_MOV_EBP(0x55,regn)			//mov %edx, regn(%ebp)
      }
    }
#elif defined(_WIN64)
  // Win64: rcx, rdx, r8, r9, then the stack. The caller reserves 32 bytes of shadow space at
  // (%rsp), so argument n >= 4 lives at 8*n(%rsp) of the caller (potion_jit_proto keeps
  // protoargs >= 4 words below the locals) and at 16+8*n(%rbp) of the callee.
  // r11 is the scratch for the stack arguments (volatile, rbx is not).
  switch (argn) {
  case 0: //rcx Potion *P
    if (out == 2) { // mov $regn, %rcx
      X86_PRE(); ASM(0xc7); ASM(0xc1); ASMI(regn);
    } else {
      X86_PRE(); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x4d,regn)
    }
    break;
  case 1: //rdx PN cl
    if (out == 2) { // mov $regn, %rdx
      X86_PRE(); ASM(0xc7); ASM(0xc2); ASMI(regn);
    } else {
      X86_PRE(); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x55,regn)
    }
    break;
  case 2: //r8 self
    if (out == 2) { // mov $regn, %r8
      ASMS("\x49\xc7\xc0"); ASMI(regn);
    } else {
      ASM(0x4c); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x45,regn)
    }
    break;
  case 3: //r9
    if (out == 2) { // mov $regn, %r9
      ASMS("\x49\xc7\xc1"); ASMI(regn);
    } else {
      ASM(0x4c); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x4d,regn)
    }
    break;
  default: {
    int disp = argn * (int)sizeof(PN);
    if (out == 2) { // movq $imm32, 8*argn(%rsp), sign extended
      X86_PRE();
      if (disp < 0x80) { ASMS("\xc7\x44\x24"); ASM(disp); }
      else { ASMS("\xc7\x84\x24"); ASMI(disp); }
      ASMI(regn);
    } else if (out) { // mov -regn(%rbp), %r11; mov %r11, 8*argn(%rsp)
      ASM(0x4c); ASM(0x8b); ASM_MOV_EBP(0x5d,regn)
      ASM(0x4c); ASM(0x89);
      if (disp < 0x80) { ASMS("\x5c\x24"); ASM(disp); }
      else { ASMS("\x9c\x24"); ASMI(disp); }
    } else { // mov 16+8*argn(%rbp), %r11; mov %r11, -regn(%rbp)
      disp += 2 * (int)sizeof(PN);
      ASM(0x4c); ASM(0x8b);
      if (disp < 0x80) { ASM(0x5d); ASM(disp); }
      else { ASM(0x9d); ASMI(disp); }
      ASM(0x4c); ASM(0x89); ASM_MOV_EBP(0x5d,regn)
    }
    break;
  }
  }
#else
  // sysv amd64 only (rdi,rsi,rdx,rcx,r8,r9), windows msvc not supported (rcx,rdx,r8,r9)
  // xmm0-7 not yet
  switch (argn) {
  case 0: //rdi Potion *P
    if (out == 2) { // unused - mov $regn, %rdi
      X86_PRE(); ASM(0xc7); ASM(0xc7); ASMI(regn);
    } else {
      X86_PRE(); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x7d,regn) // mov -regn(%rbp), %rdi
    }
    break;
  case 1: //rsi PN cl
    if (out == 2) { // unused - mov $regn, %rsi
      X86_PRE(); ASM(0xc7); ASM(0xc6); ASMI(regn);
    } else { // mov -regn(%rbp), %rsi
      X86_PRE(); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x75,regn)
    }
    break;
  case 2: //rdx self
    if (out == 2) { // unused - mov $regn, %rdx
      X86_PRE(); ASM(0xc7); ASM(0xc2); ASMI(regn);
    } else { // mov -regn(%rbp), %rdx
      X86_PRE(); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x55,regn)
    }
    break;
  case 3: //rcx
    if (out == 2) { // 1st default arg - mov $regn, %rcx
      X86_PRE(); ASM(0xc7); ASM(0xc1); ASMI(regn);
    } else { // mov -regn(%rbp), %rcx
      X86_PRE(); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x4d,regn)
    }
    break;
  case 4: //r8
    if (out == 2) { // 2nd default arg - mov $regn, %r8
      ASMS("\x49\xc7\xc0"); ASMI(regn);
    } else { // mov -regn(%rbp), %r8
      ASM(0x4c); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x45,regn)
    }
    break;
  case 5: //r9
    if (out == 2) { // 3rd default arg - mov $regn, %r9
      ASMS("\x49\xc7\xc1"); ASMI(regn);
    } else { // mov -regn(%rbp), %r9
      ASM(0x4c); ASM(out ? 0x8b : 0x89); ASM_MOV_EBP(0x4d,regn)
    }
    break;
    default: // can only pass max 6 arg via regs, rest on stack
      if (out == 2) { // a default arg: mov $imm32, N(%rsp), sign extended
	X86_PRE();
	if (argn == 6) { ASMS("\xc7\x04\x24"); }
	else { ASMS("\xc7\x44\x24"); ASM((argn - 6) * sizeof(PN)); }
	ASMI(regn);
      } else if (out) {
	/* r11 is the scratch (caller-saved): rbx must survive, the C code calling a jitted function keeps values in it */
	ASM(0x4C); ASM(0x8B); ASM_MOV_EBP(0x5d,regn) // mov %rbp(A) %r11
	if (argn == 6) {
	  ASM(0x4C); ASMS("\x89\x1c\x24");    // mov %r11 (%rsp)
	} else {
	  ASM(0x4C); ASMS("\x89\x5c\x24"); ASM((argn - 6) * sizeof(PN)); // mov %r11 N(%rsp)
	}
      } else {
	ASM(0x4C); ASM(0x8b); ASM(0x5d); ASM((argn - 4) * sizeof(PN)); // mov N(%rbp), %r11
	ASM(0x4C); ASM(0x89); ASM_MOV_EBP(0x5d,regn) // mov %r11 -A(%rbp)
      }
    break;
  }
#endif
}

void potion_x86_setup(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp) {
  ASM(0x55); 				// push %rbp
  X86_PRE(); ASM(0x89); ASM(0xE5); 	// mov %rsp,%rbp
}

void potion_x86_stack(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long need) {
  /* maintain 16-byte stack alignment.  OS X in particular requires it, because
   * it expects to be able to use movdqa on things on the stack.
   * we factor in the offset from our saved ebp and return address, so that
   * adds 8 for x86 and 0 (mod 16) for x86_64.  */
  int rsp = X86C(16,0,0,0)+((need-X86C(8,0,0,0)+15)&~(15));
  if (rsp >= 0x80) {
    X86_PRE(); ASM(0x81); ASM(0xEC); ASMI(rsp); // sub rsp, %esp
  } else {
    X86_PRE(); ASM(0x83); ASM(0xEC); ASM(rsp);  // sub rsp, %esp
  }
}

void potion_x86_registers(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long start) {
  // (Potion *, self) in the first argument slot, self in the first register
  // DBG_v(";regs start %ld\n", start);
  X86_ARGI(start - 3, 0);
  X86_ARGI(start - 2, 1);
  X86_ARGI(start - 1, 2);
  X86_ARGI(0, 2);
  /* nil locals, as the VM: setlocal of a captured one needs something there, and a
     local which is read before any assignment (if (c): a = 1. a) is nil, not what the
     stack slot held (the arguments are stored after this) */
  {
    int argx = 0, regs = PN_INT(f->stack);
    for (argx = 0; argx < PN_TUPLE_LEN(f->locals); argx++) {
      X86_MOVQ(regs + argx, PN_NIL);
    }
  }
}

void potion_x86_local(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long reg, long arg) {
  X86_ARGI(reg, 3 + arg);
}

void potion_x86_upvals(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, long lregs, long start, int upc) {
  int upi;
  for (upi = 0; upi < upc; upi++) {
    int n = sizeof(struct PNClosure) + ((upi + 1) * sizeof(PN));
    X86_MOV_RBP(0x8B, start - 2); 	// mov -0x8(%ebp), %eax
    X86_PRE(); ASM(0x8B);  		// mov n(%eax), %eax
    if (n >= 0x80) { ASM(0x80); ASMI(n); } // if more than ~15 upvals
    else { ASM(0x40); ASM(n); }
    X86_MOV_RBP(0x89, lregs + upi);     // mov %eax, -0x8(%ebp)
  }
}

void potion_x86_jmpedit(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, unsigned char *asmj, int dist) {
  *((int *)asmj) = dist;
}

void potion_x86_move(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOV_RBP(0x8B, op.b);
  X86_MOV_RBP(0x89, op.a);
}

void potion_x86_loadpn(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOVQ(op.a, op.b);
}

PN potion_f_values(Potion *P, PN cl) {
  return potion_fwd(PN_PROTO(PN_CLOSURE(cl)->data[0])->values);
}

void potion_x86_loadk(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(start - 2, 1);
  X86_PRE(); ASM(0xB8); ASMN(potion_f_values);		// mov &potion_f_values %rax
  ASM(0xFF); ASM(0xD0); 				// callq %rax
  X86_PRE(); ASM(0x05); ASMI(sizeof(struct PNTuple)
			     + (op.b * sizeof(PN)));	// add N,%rax
  X86_PRE(); ASM(0x8B); ASM(0); 			// mov (%rax) %rax
  X86_MOV_RBP(0x89, op.a);				// mov %eax,-A(%ebp)
}

void potion_x86_self(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOV_RBP(0x8B, start - 1);			// mov %rsp(self), %rax
  X86_MOV_RBP(0x89, op.a);			// mov %eax,-A(%ebp)
}


// reg[op.a] = PN_IS_REF(locals[op.b]) ? PN_DEREF(locals[op.b]) : locals[op.b];
void potion_x86_getlocal(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long regs) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  PN_HAS_UPVALS(up);
  X86_MOV_RBP(0x8B, regs + op.b); 		// mov %ebp(B) %eax
  if (up) { // upvals need to be deref'd
    ASMS("\xF6\xC0\x01" 		// test 0x1 %al
	 "\x75"); ASM(X86C(19,20, 0,0)); 		// jnz a
    ASMS("\xF7\xC0"); ASMI(PN_REF_MASK); 	// test REFMASK %eax
    ASM(0x74); ASM(X86C(11,12, 0,0)); 		// jz a
    ASMS("\x81\x38"); ASMI(PN_TWEAK); 	// cmpq WEAK (%eax)   # 0x250004
    ASM(0x75); ASM(X86C(3,4, 0,0)); 		// jnz a
    X86_PRE(); ASM(0x8B); ASM(0x40);
               ASM(sizeof(struct PNObject)); 	// mov N(%eax) %eax;  #WeakRef->data (Obj+PN)
  }
  X86_MOV_RBP(0x89, op.a); 		     // a: mov %eax %esp(A)
}

// if (PN_IS_REF(locals[op.b])) PN_DEREF(locals[op.b])  = reg[op.a];
// else locals[op.b] = reg[op.a];
PN potion_f_touch(Potion *P, PN cl);
void potion_x86_setlocal(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long regs, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  PN_HAS_UPVALS(up);
  X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55, op.a) 	// mov %rsp(A) %rdx
  if (up) { // upvals need to be deref'd
    X86_MOV_RBP(0x8B, regs + op.b); 			// mov %rsp(B) %rax
    ASMS("\xF6\xC0\x01" 				// test 0x1 %al
	 "\x75"); ASM(X86C(19,20, 0,0) + 2); 		// jnz a
    ASMS("\xF7\xC0"); ASMI(PN_REF_MASK); 		// test REFMASK %eax
    ASM(0x74); ASM(X86C(11,12, 0,0) + 2); 		// jz a
    ASMS("\x81\x38"); ASMI(PN_TWEAK); 			// cmpq WEAK (%rax) # 0x250004
    ASM(0x75); ASM(X86C(3,4, 0,0) + 2); 		// jnz a
    X86_PRE(); ASM(0x89); ASM(0x50);
               ASM(sizeof(struct PNObject)); 		// mov %rdx N(%rax)
    // the box got the value; like the VM, do not overwrite the box in the local
    ASM(0xEB); ASM(X86_PRE_T + 1 + ((regs + op.b) > X86C(31,15, 0,0) ? 5 : 2)); // jmp end
  }
  X86_PRE(); ASM(0x89); ASM_MOV_EBP(0x55, regs + op.b)// a: mov %rdx %rsp(B)
  // end:
  if (up) { /* the box (or the new value) may be old while the value is young: write barrier */
    X86_ARGO(start - 3, 0);
    X86_ARGO(regs + op.b, 1);
    X86_PRE(); ASM(0xB8); ASMN(potion_f_touch);	// mov &potion_f_touch %rax
    ASM(0xFF); ASM(0xD0);			// callq %rax
  }
}

// reg[op.a] = PN_DEREF(upvals[op.b])
void potion_x86_getupval(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long lregs) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOV_RBP(0x8B, lregs + op.b);
  X86_PRE(); ASM(0x8B); ASM(0x40); ASM(sizeof(struct PNObject));
  X86_MOV_RBP(0x89, op.a);
}

// PN_DEREF(upvals[op.b]) = reg[op.a]
void potion_x86_setupval(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long lregs, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55, op.a) 		// mov -A(%rbp) %edx
  X86_MOV_RBP(0x8B, lregs + op.b); 				// mov %rsp(B) %rax
  X86_PRE(); ASM(0x89); ASM(0x50); ASM(sizeof(struct PNObject));// mov %rdx %rax.data
  X86_ARGO(start - 3, 0);				// the box may be old, the value young: write barrier
  X86_ARGO(lregs + op.b, 1);
  X86_PRE(); ASM(0xB8); ASMN(potion_f_touch);		// mov &potion_f_touch %rax
  ASM(0xFF); ASM(0xD0);					// callq %rax
}

void potion_x86_global(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 1);
  X86_ARGO(op.b, 2);
  X86_PRE(); ASM(0xB8); ASMN(potion_define_global);     // mov &potion_define_global, %rax
  ASM(0xFF); ASM(0xD0);					// callq %rax
  X86_MOV_RBP(0x8B, op.b); 				// mov -B(%rbp) %eax
  X86_PRE(); ASM(0x89); ASM_MOV_EBP(0x45, op.a) 	// mov %eax -A(%rbp)
}

void potion_x86_newtuple(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_PRE(); ASM(0xB8); ASMN(potion_tuple_empty);// mov &potion_tuple_empty %rax
  ASM(0xFF); ASM(0xD0); 			 // callq %rax
  X86_MOV_RBP(0x89, op.a); 			 // mov %rax local
}

// the fast version for unsafe unchecked direct access to the PNTuple offset
// with immediate constant directly, and the indirect version uses R(B-1024)
void potion_x86_gettuple(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(op.a, 0);				// movq -A(%rbp), %rdi
  X86_PRE(); ASM(0xB8); ASMN(potion_fwd);	// mov &potion_fwd, %rax
  ASM(0xFF); ASM(0xD0);				// callq %rax
  if (op.b & ASM_TPL_IMM) { // not immediate index. R(B-1024)
    X86_PRE();ASM(0x8b);ASM_MOV_EBP(0x55,op.b-ASM_TPL_IMM); // mov -B-1024(%rbp) %rdx
    X86_PRE();ASMS("\xd1\xea");                // shr %rdx,1
    //ASM(0xcc);                  // displacement: 0x90 or 0xd0
    X86_PRE();ASM(0x8b);ASM(0x44);ASM((5+PN_SIZE_T)<<4);ASM(0x10);// mov 0x10(%rax,%rdx,PN_SIZE_T),%rax
  } else { // immediate index B
    X86_PRE();ASM(0xc7);ASM(0xc2);ASMI(op.b+2);         // mov B+$2, %rdx #PNTuple+2
    X86_PRE();ASM(0x8b);ASM(0x04);ASM((5+PN_SIZE_T)<<4);// mov (%rax,%rdx,PN_SIZE_T),%rax
  }
  X86_MOV_RBP(0x89, op.a); 		    	// mov %rax local
  return;
}

void potion_x86_settuple(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 1);
  X86_ARGO(op.b, 2);
  X86_PRE(); ASM(0xB8); ASMN(potion_tuple_push);// mov &potion_tuple_push %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_gettable(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  //X86_ARGO(0, 1);
  X86_ARGO(op.a, 2);
  X86_ARGO(op.b, 3);
  X86_PRE(); ASM(0xB8); ASMN(potion_table_at);  // mov &potion_table_set %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_settable(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 1);
  X86_ARGO(op.a + 1, 2);
  X86_ARGO(op.b, 3);
  X86_PRE(); ASM(0xB8); ASMN(potion_table_set); // mov &potion_table_set %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_newlick(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  int nnil = 0;
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 1);
  if (op.b > op.a) {
    X86_ARGO(op.a + 1, 2);
  } else {
    nnil = 1;
    X86_MOVQ(op.a, PN_NIL);
    X86_ARGO(op.a, 2);
  }
  if (op.b > op.a + 1) {
    X86_ARGO(op.b, 3);
  } else {
    if (!nnil) { X86_MOVQ(op.a, PN_NIL); }
    X86_ARGO(op.a, 3);
  }
  X86_PRE(); ASM(0xB8); ASMN(potion_lick); 	// mov &potion_lick %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_getpath(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 2);
  X86_ARGO(op.b, 3);
  X86_PRE(); ASM(0xB8); ASMN(potion_obj_get); 	// mov &potion_obj_get %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_setpath(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 2);
  X86_ARGO(op.a + 1, 3);
  X86_ARGO(op.b, 4);
  X86_PRE(); ASM(0xB8); ASMN(potion_obj_set); 	// mov &potion_obj_set %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
}

void potion_x86_add(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MATH(1, potion_obj_add, {
    X86_PRE(); ASM(0xFF); ASM(0xCA);     // dec %rdx
    X86_PRE(); ASM(0x01); ASM(0xD0);     // add %rdx,%rax: sets OF (lea did not: a tagged overflow wrapped around)
    ASM(0x70); ASM(2);                   // jo +2
  });
}

void potion_x86_sub(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MATH(1, potion_obj_sub, {
    X86_PRE(); ASM(0x29); ASM(0xD0); // sub %edx %eax
    ASM(0x70); ASM(X86_PRE_T + 4);   // jo +4
    X86_PRE(); ASM(0xFF); ASM(0xC0); // inc %eax
  });
}

void potion_x86_mult(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MATH(1, potion_obj_mult, {
    X86_PRE(); ASMS("\xD1\xFA"); 	// sar %rdx
    X86_PRE(); ASMS("\xFF\xC8"); 	// dec %rax
    X86_PRE(); ASMS("\x0F\xAF\xC2"); 	// imul %rdx %rax
    ASM(0x70); ASM(X86_PRE_T + 4);      // jo +4
    X86_PRE(); ASMS("\xFF\xC0"); 	// inc %rax
  });
}

/* / % and **: the C helpers (an inline idiv traps on a zero divisor, and the
   promotion of an out-of-range quotient to a double belongs there too) */
#define X86_DIVREM(fn) \
  PN_OP op = PN_OP_AT(f->asmb, pos); \
  X86_ARGO(start - 3, 0); 			/* mov &P 0(%esp) */ \
  X86_ARGO(op.a, 1); 	  			/* mov A  1(%esp) */ \
  X86_ARGO(op.b, 2); 	  			/* mov B  2(%esp) */ \
  X86_PRE(); ASM(0xB8); ASMN(fn); 		/* mov &fn %rax */ \
  ASM(0xFF); ASM(0xD0); 			/* callq %rax */ \
  X86_MOV_RBP(0x89, op.a) 			/* mov %rax local */

void potion_x86_div(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  X86_DIVREM(potion_div);
}

void potion_x86_rem(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  X86_DIVREM(potion_rem);
}

void potion_x86_pow(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  X86_DIVREM(potion_pow);
}

void potion_x86_neq(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0); 			// mov &P 0(%esp)
  X86_ARGO(op.a, 1); 	  			// mov A  1(%esp)
  X86_ARGO(op.b, 2); 	  			// mov B  2(%esp)
  X86_PRE(); ASM(0xB8); ASMN(potion_vm_neq); 	// mov &potion_vm_neq %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
  //x86_cmp(P, asmp, op, 0x75, 0x74);	 // jne
  //X86_CMP(0x75, 0x85);	 	 // jne
}

void potion_x86_eq(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0); 			// mov &P 0(%esp)
  X86_ARGO(op.a, 1); 	  			// mov A  1(%esp)
  X86_ARGO(op.b, 2); 	  			// mov B  2(%esp)
  X86_PRE(); ASM(0xB8); ASMN(potion_vm_eq); 	// mov &potion_vm_eq %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
  //x86_cmp(P, asmp, op, 0x74, 0x75);	 // je
  //X86_CMP(0x74, 0x84);		 // je
}

void potion_x86_lt(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_NUMCMP(0x7C, potion_vm_lt);
}

void potion_x86_lte(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_NUMCMP(0x7E, potion_vm_lte);
}

void potion_x86_gt(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_NUMCMP(0x7F, potion_vm_gt);
}

void potion_x86_gte(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_NUMCMP(0x7D, potion_vm_gte);
}

void potion_x86_bitn(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MATH(0, potion_obj_bitn, {
    X86_PRE(); ASM(0xF7); ASM(0xD0); // not %eax
    X86_PRE(); ASM(0xFF); ASM(0xC0); // inc %rax
  });
}

void potion_x86_bitl(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MATH(1, potion_obj_bitl, {
      ASMS("\xD1\xF8" 		// sar %eax
	   "\xD1\xFA" 		// sar %edx
	   "\x89\xD1" 		// mov %edx %ecx
	   "\x89\xC2" 		// mov %eax %edx
	   "\xD3\xE0"); 	// sal %cl %eax
      ASM(0x70); ASM(6);        // jo +6
      ASMS("\x8D\x44\x00\x01"); // lea 0x1(%eax,%eax,1),%eax
  });
}

void potion_x86_bitr(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MATH(1, potion_obj_bitr, {
    ASMS("\xD1\xF8" 		// sar %rax
	 "\xD1\xFA"		// sar %edx
	 "\x89\xD1"		// mov %edx %ecx
	 "\x89\xC2"		// mov %eax %edx
	 "\xD3\xF8");		// sar %cl %eax
    ASM(0x70); ASM(6);          // jo +6
    ASMS("\x8D\x44\x00\x01");	// lea 0x1(%eax,%eax,1),%eax
  });
}

void potion_x86_def(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 2);
  X86_ARGO(op.a + 1, 3);
  X86_ARGO(op.b, 4);
  X86_PRE(); ASM(0xB8); ASMN(potion_def_method); // mov &potion_def_method %rax
  ASM(0xFF); ASM(0xD0); // callq %rax
  X86_MOV_RBP(0x89, op.a); // mov %rax local
}

void potion_x86_bind(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0); 			// mov &P 0(%esp)           (0, 3)
  X86_ARGO(op.b, 1);				// mov B  1(%esp) - new env (7, 3)
  X86_ARGO(op.a, 2);				// mov A  2(%esp)           (7, 3)
  X86_PRE(); ASM(0xB8); ASMN(potion_bind); 	// mov &potion_bind %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_message(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0); 			// mov &P 0(%esp)           (0, 3)
  X86_ARGO(op.b, 1); 	  			// mov B  1(%esp) - new env (7, 3)
  X86_ARGO(op.a, 2); 	  			// mov A  2(%esp)           (7, 3)
  X86_PRE(); ASM(0xB8); ASMN(potion_message); 	// mov &potion_message %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_jmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, PNJumps *jmps, size_t *offs, int *jmpc) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  TAG_JMP(pos + op.a);
}

void potion_x86_test_asm(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, int test) {
  int false1, false2, true1;
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOV_RBP(0x8B, op.a); 				// mov -A(%rbp) %rax
  X86_PRE(); ASM(0x83); ASM(0xF8); ASM(PN_FALSE); 	// cmp FALSE %rax
  TAG_PREP(false1); ASM(0x74); ASM(0);			// je false (+13,21)
  X86_PRE(); ASM(0x85); ASM(0xC0); 			// test %rax %rax
  TAG_PREP(false2); ASM(0x74); ASM(0);			// jz false (+9,16)
  X86_MOVQ(op.a, test ? PN_FALSE : PN_TRUE); 		// -A(%rbp) = TRUE
  TAG_PREP(true1); ASM(0xEB); ASM(0);			// jmp true (+7,14)
  TAG_LABEL(false1); TAG_LABEL(false2);			//false:
  X86_MOVQ(op.a, test ? PN_TRUE : PN_FALSE); 		// -A(%rbp) = FALSE
  TAG_LABEL(true1);					//true:
}

void potion_x86_test(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  potion_x86_test_asm(P, f, asmp, pos, 0);
}

void potion_x86_not(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  potion_x86_test_asm(P, f, asmp, pos, 1);
}

void potion_x86_cmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0); 			// mov &P 0(%esp)
  X86_ARGO(op.a, 1); 	  			// mov A  1(%esp)
  X86_ARGO(op.b, 2); 	  			// mov B  2(%esp)
  X86_PRE(); ASM(0xB8); ASMN(potion_vm_cmp); 	// mov &potion_vm_cmp %rax
  ASM(0xFF); ASM(0xD0); 			// callq %rax
  X86_MOV_RBP(0x89, op.a); 			// mov %rax local
}

void potion_x86_testjmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, PNJumps *jmps, size_t *offs, int *jmpc) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOV_RBP(0x8B, op.a); 				// mov -A(%rbp) %rax
  X86_PRE(); ASM(0x83); ASM(0xF8); ASM(PN_FALSE); 	// cmp FALSE %rax
  ASM(0x74); ASM(X86C(9,10, 0,0)); 			// jz false (+9)
  X86_PRE(); ASM(0x85); ASM(0xC0); 			// test %rax %rax
  ASM(0x74); ASM(5);					// jz false (+5)
  TAG_JMP(pos + op.b);					//true:
} // false:

void potion_x86_notjmp(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, PNJumps *jmps, size_t *offs, int *jmpc) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  DBG_t("; notjmp %d => %d\n", op.a, op.b);
  X86_MOV_RBP(0x8B, op.a);				// mov -A(%rbp) %rax
  X86_PRE(); ASM(0x83); ASM(0xF8); ASM(PN_FALSE);	// cmp FALSE %rax
  ASM(0x74); ASM(X86C(4,5, 0,0));			// jz false (+4)
  X86_PRE(); ASM(0x85); ASM(0xC0);			// test %rax %rax
  ASM(0x75); ASM(5);					// jnz true (+5)
  TAG_JMP(pos + op.b);					//false:
} // true:

void potion_x86_named(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  int tag;
  PN_OP op = PN_OP_AT(f->asmb, pos);
  DBG_t("; named %d %d\n", op.a, op.b);
  X86_ARGO(start - 3, 0); 				//P
  X86_ARGO(op.a, 1);      				//cl
  X86_ARGO(op.b - 1, 2);  				//name
  X86_PRE(); ASM(0xB8); ASMN(potion_sig_find); 		// mov &potion_sig_find %rax
  ASMS("\xFF\xD0"					// callq %eax
       "\x85\xC0");					// test %eax %eax
  TAG_PREP(tag);
  ASM(0x78); ASM(0);					// js +12
  X86_PRE(); ASM(0xF7); ASM(0xD8);			// neg %rax
  X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55, op.b)		// mov -B(%rbp) %rdx
#if PN_SIZE_T != 8
  ASM(0x89); ASM(0x54); ASM_MOV_EBP(0x85, op.a + 2)	// mov %edx -A(%ebp,%eax,4)
#else
  if (op.a + 2 > 15) {
    DBG_v("named: mov %%rdx -A=%d(%%rbp,%%rax,8)\n", op.a + 2); //!! +2 only XXX
    X86_PRE(); ASM(0x89); ASM(0x94); ASM(0xC5); ASMI(RBPN(op.a + 2)); // disp32
  } else {
    X86_PRE(); ASM(0x89); ASM(0x54); ASM(0xC5); ASM(RBP(op.a + 2)); // mov %rdx -A(%rbp,%rax,8)
  }
#endif
  TAG_LABEL(tag);
}

void potion_c_defaults(PN sig, int from, int to, PN *args); // core/compile-c.c
/* self and up to 6 arguments: the helper below takes 10 C arguments, the widest call */
#define X86_DEFAULTS_MAX 7
/* OP_CALL with fewer arguments than the closure's arity: the argument count check
   and the defaults of its own signature, as in the VM and the arm64 jit. The call
   site filled the defaults of its first nested function, whichever was called. */
static PN potion_x86_call_defaults(Potion *P, PN callable, PN argcn, PN a0, PN a1,
                                   PN a2, PN a3, PN a4, PN a5, PN a6) {
  vPN(Closure) cl = PN_CLOSURE(callable);
  int argc = PN_INT(argcn), i;
  PN given[X86_DEFAULTS_MAX] = { a0, a1, a2, a3, a4, a5, a6 };
  if (PN_IS_TUPLE(cl->sig)) {
    PN err = potion_sig_check(P, cl, cl->arity, argc - 1);
    if (err) return err;
  }
  PN args[cl->arity + 1];
  for (i = 0; i < argc; i++)
    args[i] = given[i];
  potion_c_defaults(cl->sig, argc - 1, cl->arity, args + argc);
  return potion_call(P, callable, cl->arity + 1, args);
}

/* is the callee of an OP_CALL a jitted closure? Its error result ends the caller. */
static int potion_x86_jitted(Potion *P, PN callable) {
  vPN(Closure) cl;
  if (!PN_IS_CLOSURE(callable)) return 0;
  cl = PN_CLOSURE(callable);
  return cl->extra > 0 && PN_IS_PROTO(cl->data[0]) && PN_PROTO(cl->data[0])->jit == cl->method;
}

// TODO: check for bytecode nodes and jit them as well?
void potion_x86_call(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  int argc = op.b - op.a; // including self
  int i, tag_a1, tag_a2, tag_b, tag_c, tag_d, tag_fast = 0, tag_end = 0;

  // check type of the closure
  X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x45, op.a)		// mov %rbp(A) %rax
  ASM(0xF6); ASM(0xC0); ASM(0x01);			// test 0x1 %al
  TAG_PREP(tag_a1);
  ASM(0x75); ASM(X86C(56,68, 3,op.a));	 		// jnz [a]
  ASM(0xF7); ASM(0xC0); ASMI(PN_REF_MASK);		// test REFMASK %eax
  TAG_PREP(tag_a2);
  ASM(0x74); ASM(X86C(48,60, 5,op.a));			// jz [a]
  X86_PRE(); ASM(0x83); ASM(0xE0); ASM(0xF8);		// and ~PRIMITIVE %rax

  // if a class, pull out the constructor
  ASM(0x81); ASM(0x38); ASMI(PN_TVTABLE);		// cmpq VTABLE (%eax)  # 0x25000a
  TAG_PREP(tag_c);
  ASM(0x75); ASM(X86C(13,20, 1, start-3));		// jnz [c]
  X86_ARGO(start - 3, 0);				// mov &P 0(%esp)
  X86_ARGO(op.a, 2);					// mov A 2(%esp)
  X86_PRE(); ASM(0xB8); ASMN(potion_object_new);	// mov &potion_object_new %rax
  ASM(0xFF); ASM(0xD0); 				// callq %rax
  X86_MOV_RBP(0x89, op.a + 1); 			        // mov %rax local
  X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x45, op.a)		// mov %rbp(A) %rax
  X86_PRE(); ASM(0x8B); ASM(0x40);
    ASM((char *)&((struct PNVtable *)P->lobby)->ctor
	- (char *)P->lobby); 				// mov N(%rax) %rax
  X86_PRE(); ASM(0x89); ASM_MOV_EBP(0x45, op.a)		// mov %rax %rbp(A)

  // check type of the closure
  TAG_LABEL(tag_c);
  ASM(0x81); ASM(0x38); ASMI(PN_TCLOSURE);	     // c: cmpq CLOSURE (%eax) # 0x250005
  TAG_PREP(tag_d);
  ASM(0x74); ASM(X86C(22,30, 2,op.a));			// jz [d]

  // if not a closure, get the type's closure
  X86_MOV_RBP(0x8B, op.a);
  TAG_LABEL(tag_a1); TAG_LABEL(tag_a2);
  X86_MOV_RBP(0x89, op.a + 1);
  X86_ARGO(start - 3, 0);			     // a: mov &P 0(%esp)
  X86_ARGO(op.a, 1);					// mov A 1(%esp)
  X86_PRE(); ASM(0xB8); ASMN(potion_obj_get_call); 	// mov &potion_obj_get_call %rax
  ASM(0xFF); ASM(0xD0); 			        // callq *%rax
  TAG_PREP(tag_b);
  ASM(0xEB); ASM(X86C(3,4, 1,op.a)); 		       	// jmp [b]

  // get the closure's function
  TAG_LABEL(tag_d);
  X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x45, op.a)      // d: mov %rbp(A) %rax
  //[b]: the closure in %rax
  TAG_LABEL(tag_b);
  /* fewer arguments than the callee's arity: the helper checks the count and fills
     the defaults of the callee's own signature (the call site does not know the callee) */
  if (argc <= X86_DEFAULTS_MAX) {
    X86_MOV_RBP(0x89, op.a);                           // mov %rax %rbp(A): the closure
    ASM(0x81); ASM(0x78); ASM(offsetof(struct PNClosure, arity));
      ASMI(argc - 1);                                  // cmpl $numargs, arity(%rax)
    ASM(0x0F); ASM(0x8E); TAG_PREP4(tag_fast); ASMI(0); // jle [fast]
    X86_ARGO(start - 3, 0);                            // P
    X86_ARGO(op.a, 1);                                 // the closure
    X86_ARGO_IMM(PN_NUM(argc), 2);                     // self and the arguments
    for (i = 0; i < argc; i++)
      X86_ARGO(op.a + 1 + i, 3 + i);
    X86_PRE(); ASM(0xB8); ASMN(potion_x86_call_defaults); // mov &potion_x86_call_defaults %rax
    ASM(0xFF); ASM(0xD0);                              // callq *%rax
    ASM(0xE9); TAG_PREP4(tag_end); ASMI(0);            // jmp [end]
    TAG_LABEL4(tag_fast);
  }
  X86_PRE(); ASM(0x8B); ASM(0x40);
             ASM(sizeof(struct PNObject));	     // mov N(%rax) %rax: the method

  // (Potion *, CL) as the first arguments
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.a, 1);
  DBG_t("; call %ld[0] %d[1] ", start-3, op.a);
  for (i=2; i <= argc+1; i++) {
    DBG_t("%d[%d] ", op.a + i - 1, i);
    X86_ARGO(op.a + i - 1, i);				// mov regn, i(%esp)
  }
  /* a native with optional parameters (|loop=o,mode=N) cannot see how many arguments were given:
   * the omitted ones in registers are nil, not whatever the register held */
#if PN_SIZE_T == 8
  /* up to the C slots of the widest native signature (10: P, cl, self + 7 arguments);
   * the 7th+ go to the stack slots that potion_jit_proto reserves */
# define X86_PAD_MAX 10
  for (i = argc + 2; i <= X86_PAD_MAX; i++)
    X86_ARGO_IMM(PN_NIL, i);
#endif
  DBG_t("\n");
  ASM(0xFF); ASM(0xD0); 				// callq *%rax
  if (argc <= X86_DEFAULTS_MAX) TAG_LABEL4(tag_end);
  { /* an error which ended a jitted callee ends this function too, as in the VM (which
       runs the callee in its own run-loop) and the arm64 jit */
    int ok1, ok2, ok3, ok4;
    ASMS("\xA8\x01");					// test $1, %al: an integer
    TAG_PREP(ok1); ASM(0x75); ASM(0);			// jne [ok]
    X86_PRE(); ASMS("\xF7\xC0"); ASMI(PN_REF_MASK);	// test $~7, %rax: nil, bool
    TAG_PREP(ok2); ASM(0x74); ASM(0);			// je [ok]
    ASM(0x81); ASM(0x38); ASMI(PN_TERROR);		// cmpl $PN_TERROR, (%rax)
    TAG_PREP(ok3); ASM(0x75); ASM(0);			// jne [ok]
    X86_MOV_RBP(0x89, op.a + 1);			// mov %rax %rbp(A+1): keep the error
    X86_ARGO(start - 3, 0);				// P
    X86_ARGO(op.a, 1);					// the callee
    X86_PRE(); ASM(0xB8); ASMN(potion_x86_jitted);	// mov &potion_x86_jitted %rax
    ASM(0xFF); ASM(0xD0);				// callq *%rax
    ASM(0x85); ASM(0xC0);				// test %eax, %eax
    X86_MOV_RBP(0x8B, op.a + 1);			// mov %rbp(A+1) %rax: the error
    TAG_PREP(ok4); ASM(0x74); ASM(0);			// je [ok]: not jitted
    ASM(0xC9); ASM(0xC3);				// leave; ret
    TAG_LABEL(ok1); TAG_LABEL(ok2); TAG_LABEL(ok3); TAG_LABEL(ok4);
  }
  X86_MOV_RBP(0x89, op.a); 				// mov %rax %rbp(A): disp32 beyond register 15
}

void potion_x86_callset(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.b, 1);
  X86_PRE(); ASM(0xB8); ASMN(potion_obj_get_callset); // mov &potion_obj_get %rax
  ASM(0xFF); ASM(0xD0);    // callq %rax
  X86_MOV_RBP(0x89, op.a); // mov %rax local
}

/*TODO*/
void potion_x86_tailcall(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
}

void potion_x86_return(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_MOV_RBP(0x8B, op.a); // mov -A(%rbp) %eax: a return inside a block returns its own register
  ASM(0xC9); ASM(0xC3); // leave; ret
}

PN potion_f_protos(Potion *P, PN cl, PN i) {
  PN p = PN_PROTO(PN_CLOSURE(cl)->data[0])->protos;
  PN proto = PN_TUPLE_AT(p, i);
  vPN(Closure) c = (struct PNClosure *)potion_closure_new(P, NULL,
    PN_PROTO(proto)->sig, PN_TUPLE_LEN(PN_PROTO(proto)->upvals) + 1);
  c->method = PN_PROTO(proto)->jit;
  c->data[0] = proto;
  return (PN)c;
}

PN potion_f_touch(Potion *P, PN cl) {
  if (PN_IS_PTR(cl)) PN_TOUCH(cl);
  return cl;
}

/* OP_PROTO */
void potion_x86_method(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE *pos, long lregs, long start, long regs) {
  PN_OP op = PN_OP_AT(f->asmb, *pos);
  PN proto = PN_TUPLE_AT(f->protos, op.b);
  X86_ARGO(start - 3, 0);
  X86_ARGO(start - 2, 1);
  X86_MOVQ(op.a, op.b);
  X86_ARGO(op.a, 2);
  X86_PRE(); ASM(0xB8); ASMN(potion_f_protos);	// mov &potion_f_values %rax
  ASM(0xFF); ASM(0xD0);				// callq %rax
  X86_MOV_RBP(0x89, op.a);
  X86_MOVQ(start - 3, P);
  PN_TUPLE_COUNT(PN_PROTO(proto)->upvals, i, {
    int n;
    (*pos)++;
    PN_OP opp = PN_OP_AT(f->asmb, *pos);
    if (opp.code == OP_GETUPVAL) {
      X86_PRE(); ASM(0x8B); ASM_MOV_EBP(0x55, lregs + opp.b) // mov upval %rdx
    } else if (opp.code == OP_GETLOCAL) {
      X86_ARGO(start - 3, 0);
      X86_ARGO(regs + opp.b, 1);
      X86_PRE(); ASM(0xB8); ASMN(potion_ref); 	// mov &potion_ref %rax
      ASM(0xFF); ASM(0xD0);			// callq %rax
      X86_PRE(); ASM(0x89); ASM(0xC2);		// mov %rax %rdx
      X86_MOV_RBP(0x89, regs + opp.b);		// mov %rax local
    } else {
      fprintf(stderr, "** missing an upval to proto %p\n", (void *)proto);
    }
    X86_MOV_RBP(0x8B, opp.a);			// mov cl %rax
    X86_PRE(); ASM(0x89);			// mov %rdx N(%rax)
    n = sizeof(struct PNClosure) + (sizeof(PN) * (i + 1));
    if (n >= 0x80) { ASM(0x90); ASMI(n); }
    else { ASM(0x50); ASM(n); }
    /* the closure may have been promoted by the collection of the next potion_ref allocation, while
     * it holds this young upvalue box: barrier after every store, not only at the end */
    X86_ARGO(start - 3, 0);
    X86_ARGO(op.a, 1);
    X86_PRE(); ASM(0xB8); ASMN(potion_f_touch);	// mov &potion_f_touch %rax
    ASM(0xFF); ASM(0xD0);			// callq %rax
  });
}

void potion_x86_class(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp, PN_SIZE pos, long start) {
  PN_OP op = PN_OP_AT(f->asmb, pos);
  X86_ARGO(start - 3, 0);
  X86_ARGO(op.b, 1);
  X86_ARGO(op.a, 2);
  X86_PRE(); ASM(0xB8); ASMN(potion_vm_class);	// mov &potion_vm_class %rax
  ASM(0xFF); ASM(0xD0);				// callq %rax
  X86_MOV_RBP(0x89, op.a);			// mov %rax local
}

void potion_x86_finish(Potion *P, struct PNProto * volatile f, PNAsm * volatile *asmp) {
}

/// unsigned int mcache(unsigned int uniq): the khash bucket index of the
/// method with this uniq, or PN_MCACHE_MISS. No GC pointers are embedded.
void potion_x86_mcache(Potion *P, vPN(Vtable) vt, PNAsm * volatile *asmp) {
  unsigned k;
#if PN_SIZE_T != 8
  ASMS("\x55" 				// push %ebp
       "\x89\xE5"			// mov %esp %ebp
       "\x8B\x55\x08");			// mov 0x8(%ebp) %edx
#endif
  for (k = kh_end(vt->methods); k > kh_begin(vt->methods); k--) {
    if (kh_exist(PN, vt->methods, k - 1)) {
      ASM(0x81); ASM(X86_CMP_ARG0);
        ASMI(PN_UNIQ(kh_key(PN, vt->methods, k - 1)));		// cmp NAME %edx/%edi
        ASM(0x75); ASM(X86C(7,6, 0,0));				// jnz +7/+6
      ASM(0xB8); ASMI(k - 1);					// mov INDEX %eax
#if PN_SIZE_T != 8
      ASM(0x5D);						// pop %ebp
#endif
      ASM(0xC3); // retq
    }
  }
  ASM(0xB8); ASMI(PN_MCACHE_MISS); // mov MISS %eax
#if PN_SIZE_T != 8
  ASM(0x5D);
#endif
  ASM(0xC3); // retq
}

void potion_x86_ivars(Potion *P, PN ivars, PNAsm * volatile *asmp) {
#if PN_SIZE_T != 8
  ASMS("\x55" 				// push %ebp
       "\x89\xE5"			// mov %esp %ebp
       "\x8B\x55\x08");			// mov 0x8(%ebp) %edx
#else
#endif
#if PN_SIZE_T != 8
  PN_TUPLE_EACH(ivars, i, v, {
    ASM(0x81); ASM(X86_CMP_ARG0);
    ASMI(PN_UNIQ(v));			// cmp UNIQ %edi
    ASM(0x75); ASM(X86C(7,6, 0,0));	// jnz +7
    ASM(0xB8); ASMI(i);			// mov i %rax
    ASM(0x5D);                          // pop %rbp
    ASM(0xC3);				// retq
  });
#else
  PN_TUPLE_EACH(ivars, i, v, {
    ASM(0x81); ASM(X86_CMP_ARG0);
    ASMI(PN_UNIQ(v));			// cmp UNIQ %edi
    ASM(0x75); ASM(X86C(7,6, 0,0));	// jnz +7
    ASM(0xB8); ASMI(i);			// mov i %rax
    ASM(0xC3);				// retq
  });
#endif
  X86_PRE(); ASM(0xB8); ASMN(-1);	// mov -1 %rax
#if PN_SIZE_T != 8
  ASM(0x5D);                            // pop %rbp
#endif
  ASM(0xC3);				// retq
}

MAKE_TARGET(x86);
