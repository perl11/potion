---
root: ..
layout: default
title: "pcre: regular expressions"
---
{% raw %}
# pcre: regular expressions

PCRE2 regular expressions, from the bundled `3rd/pcre` submodule (built
without the PCRE2 JIT). Load the module first:

    load "pcre"

Patterns are UTF-8 with Unicode properties (`PCRE2_UTF | PCRE2_UCP`), and
duplicate group names are allowed. Offsets are byte offsets. Numbers and
other objects used as the subject match as their string. An invalid
pattern returns an error, e.g.
`** Invalid regular expression at offset 1: missing closing parenthesis`.

All arguments are required (pass `0`, `false` for the defaults).

## String methods

| Method | Returns |
|---|---|
| `match(pattern)` | `true` if the pattern matches, else `false` |
| `captures(pattern)` | the first match as `(match, group1, ...)`, unset groups `nil`; `()` if none |
| `all(pattern, limit)` | every non-overlapping match as `((start, end, group1, ...), ...)`; at most `limit`, `0` for all |
| `match_at(pattern, offset)` | the first match at or after byte `offset` as `(start, end, group1, ...)`, or `nil` |
| `subst(pattern, replacement, global)` | the string with the first match (every match if `global` is true) replaced; the string itself if nothing matched |

An empty match in `all` advances by one UTF-8 character. The replacement
syntax is PCRE2's: `$0` is the whole match, `$1` or `${1}` a group.

    "abc" match("b+")                     #=> true
    "a1b22" captures("([a-z])(\\d+)")     #=> (a1, a, 1)
    "a1b22" all("\\d+", 0)                #=> ((1, 2), (3, 5))
    "a1b22" all("\\d", 2)                 #=> ((1, 2), (3, 4))
    "a1b22" match_at("\\d+", 2)           #=> (3, 5)
    "a1b2" subst("\\d", "#", true)        #=> a#b#
    "a1b2" subst("\\d", "<$0>", false)    #=> a<1>b2

## Regex objects

A `Regex` keeps the compiled pattern for repeated use.

| Method | Returns |
|---|---|
| `Regex compile(pattern, options)` | a new Regex; `options` is the raw PCRE2 compile-option bitmask (`0` for none), UTF and UCP are always added |
| `match(subject)` | `true` or `false` |
| `replace(subject, replacement)` | the subject with the first match replaced |
| `options` | the options it was compiled with |
| `close` | frees the compiled pattern now and returns the Regex; later calls return `Regular expression is closed` |

The GC does not free the compiled PCRE2 code: `close` a Regex when a
program compiles an unbounded number of patterns.

    re = Regex compile("(\\w)(\\d+)", 0)
    re match("zz7")                       #=> true
    re replace("x9 y8", "<$2$1>")         #=> <9x> y8
    re close
{% endraw %}
