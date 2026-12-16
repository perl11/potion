---
root: ..
layout: default
title: "The AArch64 (ARM64) JIT"
---
{% raw %}
# The AArch64 (ARM64) JIT

> Status: **implemented** in `core/vm-arm.c`, backported from p2. It emits
> AArch64 code for every opcode the JIT driver dispatches: frame, register,
> control flow and the integer fast paths inline, the complex object
> operations as calls into the same C functions the bytecode VM uses.
> Apple Silicon uses `MAP_JIT`, write-protection toggles and explicit
> instruction-cache flushes. The ivar cache and the method cache are
> 32-bit clean and enabled, as on x86 and ppc.
>
> Targets: Linux aarch64 and macOS arm64. CI runs `make check` on a native
> Linux arm64 runner (`ubuntu-24.04-arm`, gcc) and on `macos-latest` (Apple
> Silicon, clang); a cross build under `qemu-aarch64` works too (see
> Testing).

---

## 1. How the potion JIT works

potion's JIT is a **template JIT**: `potion_jit_proto(P, proto)`
(`core/vm.c`) walks the bytecode of a `PNProto` once and emits native code
for each opcode into a growable buffer (`PNAsm`), then copies it to an
executable page and stores the function pointer in `f->jit`. There is **no
IR and no register allocation**: each bytecode op maps to a fixed snippet of
machine code.

### The driver: `potion_jit_proto()`

```
target->setup(P, f, &asmb);                    // prologue
// ... JIT the nested protos, compute regs, lregs, need, protoargs, rsp ...
target->stack(P, f, &asmb, rsp);               // reserve the stack frame
target->registers(P, f, &asmb, need);          // P, closure, self, nil regs
for each argument: target->local(...);         // move incoming args into regs
if (upc) target->upvals(...);                  // load the upvalues
for (pos = 0; pos < nops; pos++) {
    offs[pos] = asmb->len;                     // bytecode -> code offset
    patch the pending jumps to pos;            // via target->jmpedit
    switch (op.code) { CASE_OP(ADD, ...) ... } // target->op[opcode]
}
target->finish(...);
fn = PN_ALLOC_FUNC(asmb->len);                 // mmap an executable page
copy, flush the instruction cache, f->jit = fn
```

### The target vtable: `PNTarget` (`core/potion.h`)

`MAKE_TARGET(arch)` (`core/asm.h`) builds the `PNTarget` named
`potion_target_<arch>` from `potion_<arch>_*` functions: `setup`, `stack`,
`registers`, `local`, `upvals`, `jmpedit`, `op[OP_MAX]`, `finish`,
`mcache` and `ivars`. `config.sh` maps an `aarch64`/`arm64` compiler target
to `JIT_TARGET=ARM`, which compiles `core/vm-arm.c` and selects
`potion_target_arm` in `potion_vm_init`.

The opcode emitters have different parameter lists. `OP_F` therefore has
five fixed machine-word slots after `(P, f, asmp)`, which the driver always
passes and the emitters cast from: Darwin AArch64 passes the unnamed
arguments of a variadic call differently from ordinary parameters, so a
variadic `OP_F` would not reach the emitters there.

### The register file

All potion registers `R[0..need)` live in the native frame below the frame
pointer, `R[x]` at `x29 - (x + 1) * 8`, exactly as the x86 JIT keeps them
below `%rbp`. `need = lregs + upc + 3`:

| registers | content |
|---|---|
| `R[0]` | self, and the result |
| `R[0 .. regs)` | the bytecode registers |
| `R[regs .. lregs)` | the locals |
| `R[lregs .. lregs + upc)` | the upvalues of the closure |
| `R[need-3]`, `R[need-2]`, `R[need-1]` | `P`, the closure, self |

A JIT function is called as `f(P, closure, self, arg1, ...)`. `registers`
stores `x0`-`x2` into the last three slots and `R[0]`, and clears all other
registers to nil: locals captured by a closure must hold something, and the
GC scans the frame conservatively. `local` moves argument `n` from `x(3+n)`,
or from the caller's stack at `[x29 + 16 + 8 * (n - 5)]` from the ninth
word on.

Below the registers the frame has an outgoing area for the self and the
arguments of `OP_CALL`; the driver sizes it for the largest call of the
proto. The frame is 16-byte aligned (`sp` must be at every call).

```
x29 + 16   stack arguments of the caller
x29        saved x29, x30
x29 - 8    R[0]
...        R[need - 1]
sp         outgoing call area (self, arguments)
```

### Scratch registers

`x16` and `x17` (IP0/IP1) hold values, `x9`/`x10` are temporaries of the
multiplication overflow check, `x15` holds frame or memory offsets which do
not fit an immediate, `x0`-`x7` are the C arguments. Nothing is kept in a
register across a call: every value lives in the frame, where the GC finds
and moves it.

---

## 2. The opcodes

`core/vm.c` (`potion_vm`) is the authoritative semantics of every opcode;
the JIT computes the same values. The integer slow paths reuse the
`pn_c_*` helpers of the compile/c backend (`core/compile-c.h`), which
replicate the VM op by op.

| opcode(s) | code |
|---|---|
| MOVE, LOADPN, SELF, GETUPVAL | inline loads/stores |
| GETLOCAL, SETLOCAL | inline; with closures capturing locals (`PN_HAS_UPVALS`) the weak ref check is a call |
| SETUPVAL | call, with the VM's write barrier (`PN_TOUCH`) |
| LOADK | `potion_f_values`, then an inline load |
| ADD, SUB, MULT | inline for two integers, overflow (`adds`/`subs` + `b.vs`, `smulh`) promotes to a double in the slow path |
| DIV, REM, BITL, BITR | inline for two integers (`sdiv`, `msub`, `lslv`, `asrv`) |
| LT, LTE, GT, GTE, EQ, NEQ | inline signed compare of two integers, else `pn_c_lt`.. resp. `potion_vm_eq`/`potion_vm_neq` |
| BITN | inline for an integer (`PN_NUM(~PN_INT(n)) == -n`), else `potion_obj_bitn` |
| CMP | inline `PN_NUM(PN_INT(R[b]) - PN_INT(R[a]))` |
| POW | the VM's integer pow (`pn_c_pow`) |
| NOT, TEST, TESTJMP, NOTJMP | inline `PN_TEST`: `cmp #FALSE; ccmp #NIL` |
| JMP | `b` |
| CALL | `potion_arm_invoke`: vtable constructors, the call method of other objects, the signature check and defaults of OP_CALL, then `potion_call` |
| NAMED | `potion_sig_find` |
| PROTO | `potion_f_protos`, then the upvalue captures inline (`potion_ref` for locals) |
| GLOBAL, NEWTUPLE, GETTUPLE, SETTUPLE, GETTABLE, SETTABLE, NEWLICK, GETPATH, SETPATH, DEF, BIND, MSG, CALLSET, CLASS | the C function of the VM case |
| RETURN | epilogue returning `R[a]`; falling off the end returns `R[0]` |
| TAILCALL | never emitted by the compiler; fails at run-time with the VM's message |
| DEBUG | skipped by the driver |

Errors which the VM returns from its run-loop, the `PN_CHECK_NUM` type
errors of the arithmetic and comparison slow paths and the argument count
errors of `potion_sig_check` in OP_CALL, are returned from the JIT
function too: those helpers return a `{ value, error }` pair in `x0:x1`
(AAPCS64 returns a 16 byte struct in two registers), and the emitted code
returns `x0` when `x1` is set. The VM runs an OP_CALL of a bytecode
closure in the same run-loop, so such an error ends the callers as well:
OP_CALL of a jitted closure which returns an error returns it from the
caller, too. (A jitted closure which returns an error object as its
regular value is indistinguishable and also ends the caller.)

Jumps: a backward jump is emitted with its final offset, a forward jump
with a zero offset which `jmpedit` patches when the driver reaches the
target. `b` reaches ±128 MiB, the conditional `b.cond` ±1 MiB; a larger
function fails with `arm64 jit: branch out of range`.

### ivars and mcache

`potion_ivars` JITs a lookup `PN ivfunc(PNUniq)` per class with ivars, and
`potion_vtable_mcache` a method cache `unsigned mcache(unsigned int)` per
vtable, regenerated when a new method is defined. The method cache returns
the khash bucket index of the method (or `PN_MCACHE_MISS`), never a GC
pointer; `potion_lookup` verifies the key at that bucket. The `PNUniq`
argument is 32 bit: AAPCS64 leaves
the upper half of `x0` undefined, so both compare `w0` (`movz/movk w16;
cmp w0, w16`).

### Executable memory

`potion_mmap` maps RWX pages, with `MAP_JIT` on macOS. Code is written
between `potion_jit_write_protect(0)` and `(1)`
(`pthread_jit_write_protect_np` on macOS arm64, a no-op elsewhere), and
`__builtin___clear_cache` flushes the instruction cache after the JIT
function, an ivar function or a method cache is copied: AArch64 does not
keep the instruction cache coherent with data writes.

---

## 3. Limitations

- Continuations (`here`, `callcc`/`yield`, `core/callcc.c`) work on
  aarch64 with the VM and the JIT, and `test/runtests.sh` runs
  `test/flow/callcc.pn` and `except.pn` there. `POTION_ESP` and
  `POTION_EBP` read `sp` and `x29`. With clang, `callcc` saves x19-x28
  (`PN_SAVED_REGS` 10) and `yield` restores them in a naked function;
  with gcc, `callcc` keeps a `__builtin_setjmp` buffer (`PN_SAVED_REGS`
  5) and `yield` jumps to its receiver. A continuation can only be
  resumed on the C stack it was taken on.
- `potion_call` passes at most 15 words (self and 14 arguments), so does
  OP_CALL of the JIT; the bytecode VM calls bytecode closures with any
  number of arguments.
- The VM compares two integers in LT/LTE/GT/GTE as unsigned tagged words
  (`-1 < 1` is false with `-B`); the JITs compare them signed.
- 32-bit ARM has no JIT: `config.sh` leaves `JIT_TARGET` empty there and
  potion runs the bytecode VM.

---

## 4. Testing

### Linux aarch64: cross build + qemu (no ARM machine required)

The probe programs of `tools/config.sh`, `bin/greg` and the libuv configure
run as aarch64 binaries via binfmt_misc `qemu-aarch64-static`, which needs
`QEMU_LD_PREFIX` to find the aarch64 dynamic loader:

```sh
export QEMU_LD_PREFIX=/usr/aarch64-linux-gnu/sys-root
export CC=aarch64-linux-gnu-gcc
# on a fresh copy of the tree, not one with host objects
make CC=$CC STRIP=aarch64-linux-gnu-strip pn libs test/api/potion-test test/api/gc-test
qemu-aarch64 -L $QEMU_LD_PREFIX bin/potion -v     # ... jit=1
cmd="qemu-aarch64 -L $QEMU_LD_PREFIX bin/potion" test/runtests.sh
```

`test/runtests.sh` runs the VM (`-B`), the compiler (`-c`, then `-B` on the
`.pnb`) and the JIT (`-X`) passes over `test/**/*.pn`. If the cross
compiler's `limits.h` does not chain to the sysroot's (`#error "Assumed
value of MB_LEN_MAX wrong"` under `_FORTIFY_SOURCE`), add
`DEFINES="-DCGOTO -U_FORTIFY_SOURCE"`.

qemu user mode translates the generated aarch64 code, so this validates
codegen correctness. It does not reproduce the instruction cache or the
macOS W^X restrictions.

### macOS arm64

```sh
make
make test
```

If the JIT crashes only on macOS while the identical code works under
qemu, look at `MAP_JIT` and `pthread_jit_write_protect_np` in
`potion_mmap`/`potion_jit_write_protect` (`core/contrib.c`).
{% endraw %}
