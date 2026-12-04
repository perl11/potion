# Syntax objects

A `Syntax` is a parser: the built-in potion parser, or a greg grammar
compiled at runtime into a shared library.

## Class methods

| Method | Returns |
|---|---|
| `Syntax potion` | the potion parser |
| `Syntax get(name)` | the built-in syntax `name` (only `"potion"`); else the error `Unknown syntax: NAME` |
| `Syntax compile(name, source)` | a grammar compiled from the greg source, see below |

## Instance methods

| Method | Returns |
|---|---|
| `parse(source, filename)` | the parser's result for a String or Bytes `source`; `filename` names it in error messages |
| `parsefile(path)` | `parse` of the file's contents; `Cannot open PATH` if it cannot be read |
| `name` | the name |
| `source` | the greg source (`nil` for the built-in parser) |
| `path` | the generated `.y` file (`nil` for the built-in parser) |
| `library` | the shared library path (`static` for the built-in parser) |
| `entry` | the parse entry point (`potion_parse`, or `syntax_parse`) |

The potion parser returns the AST (a `Source`), which compiles with
`compile(nil, nil)`:

    f = Syntax potion parse("3 * 4", "<x>") compile(nil, nil)
    f call                                #=> 12

## Compiling a grammar

`Syntax compile(name, source)` writes `source` to
`.potion-syntax/NAME-HASH.y` in the current directory, runs `bin/greg` (or
the installed `greg`) and `POTION_CC` with `POTION_CFLAGS` to build
`.potion-syntax/NAME-HASH.so`, and loads it. The result is cached by the hash
of the source: compiling the same grammar again only loads the library.
It needs `core/potion.h` (in the build tree) or the installed headers.

The grammar must define the entry point

    PN syntax_parse(Potion *P, PN code, char *filename)

which returns the parse result (any value). A minimal grammar that sums
integers, as in `test/misc/syntax.pn`:

    %{
    #include <string.h>
    #include "potion.h"
    #define YYSTYPE PN
    #define YY_XTYPE Potion *
    #define YY_XVAR P
    #define YY_NAME(N) sum_##N
    #define YY_INPUT(buf, result, max) { Potion *P = G->data; \
      if (P->yypos < PN_STR_LEN(P->input)) { \
        result = max; \
        if (P->yypos + max > PN_STR_LEN(P->input)) result = PN_STR_LEN(P->input) - P->yypos; \
        memcpy(buf, PN_STR_PTR(P->input) + P->yypos, result); \
        P->yypos += max; \
      } else result = 0; }
    %}
    start = - s:sum !. { $$ = P->source = s; }
    sum   = a:num '+' - b:sum { $$ = PN_NUM(PN_INT(a) + PN_INT(b)); }
          | num
    num   = < [0-9]+ > - { $$ = PN_NUM(atoi(yytext)); }
    -     = [ \t]*
    %%
    PN syntax_parse(Potion *P, PN code, char *filename) {
      GREG *G = sum_parse_new(P);
      int oldpos = P->yypos; PN oldin = P->input, oldsrc = P->source, out;
      P->yypos = 0; P->input = code; P->source = PN_NIL;
      out = sum_parse(G) ? P->source : PN_FALSE;
      sum_parse_free(G);
      P->source = oldsrc; P->yypos = oldpos; P->input = oldin;
      return out;
    }

    sum = Syntax compile("sum", GRAMMAR)
    sum parse("1 + 20 + 300", "<sum>")    #=> 321
    sum parse("1 +", "<sum>")             #=> false

On macOS the library is linked with `-undefined dynamic_lookup`, on Windows
against `libpotion.dll`. Grammar compilation is disabled in a `SANDBOX` build.
