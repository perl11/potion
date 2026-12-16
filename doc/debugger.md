---
root: ..
layout: default
title: "The interactive loop and the debugger"
---
{% raw %}
# The interactive loop and the debugger

`potion` has two interactive modes that share one set of `:` commands:

- the **loop**: a read-eval-print loop on a terminal, with line editing and history (readline module),
- the **debugger**: a script is run line by line, with breakpoints and frame inspection.

The line editor keeps its history in `history.txt` in the current directory.

## Starting them

| command             | mode     |
|---------------------|----------|
| `potion`            | loop     |
| `potion -d`         | loop     |
| `potion -d file.pn` | debugger |

`-d` on a program turns on the instrumented VM (no JIT) and stops before every line.
In the loop `-d` is switched off again after startup: the loop *is* the interactive
front end, and the debugger would otherwise read the next input line as its own command.

## The loop

Type a line, get `=> value`. `q` or `^D` leave. The first line printed lists the commands.
An error object is printed as such (`** Syntax error before text ...`).

Every line is compiled and run as its own program: a local variable or a function assigned
in one line, `hello = (): 1.`, is gone in the next. Globals (capitalized names) and the methods
defined on the lobby or a class persist.

## `:` commands (loop and debugger)

| command | meaning |
|---------|---------|
| `:subs` | the functions defined as methods of the lobby, sorted |
| `:classes` | the classes made with `class` (and the internal `Syntax` type), not the metaclasses |
| `:methods CLASS` | the methods of CLASS |
| `:b N`, `:break N` | set a breakpoint at line N |
| `:B N` | delete the breakpoint at line N |
| `:bl`, `:list` | list the breakpoints |

A line starting with `:` that is not a command prints `unknown command`.

Breakpoints are by line number only (not per file), and are remembered for the whole
process. In the loop they can be set, but nothing runs under them: they apply to a
program that is debugged in the same process.

## The debugger commands

When a script runs under `-d`, it stops before each line and prints `(file:line):	source`
followed by the prompt `> `.

| command | meaning |
|---------|---------|
| `<enter>`, `:s`, `:step` | go to the next line, also into called functions |
| `:n`, `:next` | go to the next line of this function, running the calls in between |
| `:c`, `:cont` | continue until a breakpoint (or the end of the program) |
| `:b N`, `:break N`, `:B N`, `:bl` | breakpoints, as above |
| `:q` | leave the debugger and run the program to the end |
| `:exit` | leave the debugger and exit |
| `:h` | the help |
| `:subs`, `:classes`, `:methods CLASS` | as in the loop |
| `/l` | the locals of the stopped function, `l1 m = 9` |
| `/u` | the upvals, the variables captured from an outer function |
| `/r` | the registers of the frame |
| `/v` | the constants (values) of the function |
| `/p` | the paths (instance variables, `/x`) of the function |
| any other line | evaluated as potion code and printed |

`:n` steps over calls by comparing the register depth of the frame, so it also skips the
lines of a recursive call to the same function. A breakpoint inside a skipped call still stops.

The first stop is line 1, where `-d` puts its `load "debug", debug()` statements before the
script's first line (on the same line, so the line numbers are the script's own).
A function definition is no stop: its body is, when the function is called.

Limits:

- **Evaluation at the prompt.** The expression is compiled as a separate program. It does
  not see the local variables of the stopped function yet; use `/l` and `/u`.
- **Compiled programs.** Programs compiled with `--compile=c` or `--compile=exe` run without
  the VM debugger. Debug the source.

## Example

```
$ potion -d script.pn
c debug (:h for help, <enter> for continue)
(script.pn:1):	load "debug", debug(), sq = (n): m = n * n
> :b 2
breakpoint at line 2
> :c
breakpoint at line 2
(script.pn:2):	  m.
> /l
l0 n = 3
l1 m = 9
> :q
```

## Implementation

The `:` commands are one C function, `potion_debug_cmd` in `core/vm.c`. The debugger itself is
`potion_debug` in the same file, called by the VM for every `OP_DEBUG` instruction (the
compiler emits one per new source line of a function). `/r /l /u /v /p` read the frame layout
of the VM, `upvals | locals | self | registers`. The loop is in `core/potion.c`.
{% endraw %}
