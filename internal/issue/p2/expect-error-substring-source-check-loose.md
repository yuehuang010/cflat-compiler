# expect_error substring-source lint (check 2) accepts nearly any text

Filed 2026-11-07, residue of the expect_error leg-lint landing (`utilities/lint_test_legs.py`). Test-infra,
not a compiler defect.

Summary: check 2 must prove every `expect_error` substring occurs in some expansion of a cflat/ diagnostic
format string. `TemplateIndex.accepts` (lint_test_legs.py, `accepts` / `_match`) lets a placeholder absorb
any text, and the index holds every `std::format` / `std::vformat` in cflat/, including non-diagnostic ones
(`"{} {}"` in symbol-dump code, MainListener_Declarations.cpp ~14267, MainListener_Initializers.cpp ~5605;
`"{}:{}"`, `"{}.{}"`). So `'zzqq wwvv kkjj'`, `'x, y'`, `'Foo.Bar'` and the old wrong text
`expected ';' at 'string'` are all accepted. Only the targeted en.json-copy half of check 2 bites.

Measured 2026-11-07 (3149 live substrings): five tighter rules tried by the implementer each refused 42-448
legitimate substrings (messages assembled from several format strings, relayed clang text, pure type
spellings). Dropping format strings with fewer than 3/5/8 letters from the index refused 0 legit substrings
and still accepted every nonsense probe above - the absorb-anything placeholder is the hole, not the index.

Repro: in utilities/, `python3 -c "import lint_test_legs as L; ix=L.TemplateIndex('../cflat');
print(ix.accepts('zzqq wwvv kkjj'))"` -> True.

Fix direction: index only diagnostic sinks (`LogError*` catalog entries plus `std::format` results that flow
into one), and match nested templates (a placeholder may expand to another template, not to free text);
relayed clang text needs its own source (clang's diagnostic table, or the `clang: ` prefix as the only
allowed free text). Placeholder text matching a type spelling may need a type-name grammar.

Acceptance: the probes above are refused; 0 false refusals over the current Test/ corpus; mutation-proven
like the other checks; runtime of the static phase stays under ~10 s.

## Two attempts 2026-11-07 (box 12, Codex Luna; not landed; the scratch patch was not kept, gone 2026-11-18)

- Recursive placeholder expansion (a placeholder expands only to another template or a bounded
  type/identifier atom): over 30 s per static run, and '{} {} {}' still absorbs 'zzqq wwvv kkjj'
  word by word. Do not retry.
- Literal-run floor `need = min(3, len(sub)//2)` (the matcher already supports `need`): 42 false
  refusals over 3151 live substrings, 2 of 4 probes refused, ~7 s.
  - 29 are value-only substrings (no space outside quotes: 'Box<Col>', 'ConstArrayRef'). Rule that
    works: such a substring must occur in its own fixture's source or a direct Test/ import (legs'
    own arguments blanked; `::` and `->` normalized to `.`). 29/29 proven, and it refuses
    'Foo.Bar' / 'x, y'.
  - 13 are prose: 7 joined overload-candidate lists ('f(a), f(b)'), 3 cflat phrases the index
    misses, 3 relayed clang texts ('invokes a deleted function', 'failed to instantiate ...').
- With those rules: 4/4 probes refused, 0 false refusals, static phase 10.7 -> 15.2 s. Not landed:
  the clang relays were matched by a hardcoded phrase list (overfit to today's tests), and only
  21/300 (7%) of legit prose substrings with one word replaced by 'zzqq' were refused - a leading
  or trailing placeholder absorbs the edited word, so the floor proves little.

Open decisions before another round: where relayed clang text comes from on every host (the Mac
has no LLVM source tree; vendoring a generated list of Diagnostic*Kinds.td strings into utilities/
needs a ruling), and whether check 2 should anchor both ends of the substring on literal text
(refuse placeholder absorption at the head and tail), which the 7% figure points at.

RULED 2026-11-18 (maintainer): check 2 anchors BOTH ends of the substring on literal text of a cflat format string -
a substring may not begin or end inside a placeholder. No vendoring of clang's Diagnostic*Kinds.td strings.
(Clarified at the ruling: check 2 has no key or hash, it is a text match of free `expect_error` text against
format-string expansions; the hole is a `{}` absorbing anything.) Test consequence: the 3 legs that pin relayed
clang text ('invokes a deleted function', 'failed to instantiate ...') are re-pinned onto the cflat half of
their message; the value-only rule (substring occurs in its own fixture or a direct Test/ import) from the
2026-11-07 attempt stays. Acceptance as above: 4/4 nonsense probes refused, 0 false refusals, mutation-proven.

## Attempt 2026-11-18 (box 16, Claude Haiku; not landed - the ruling's scope needs a second look)

Implemented the ruling literally (a match starts and ends on a literal token of the format string; patch kept at
scratch/repro_keep/lint/anchored_attempt.patch in the main checkout) plus the value-only rule. Measured over the live
corpus: 386 distinct legitimate substrings (183 fixtures) refused, not 3. Of them, 156 end in a runtime value after a
literal head (`expected 2 argument(s), got 1` vs `expected {} argument(s), got {}`), 8 start in a value, 209 have a
value at both ends, 11 fail only the value-only rule, 2 match no format string. Relayed clang text is a small share.
Probes: 3/4 refused; `expected ';' at 'string'` still matches `OS returned '{}', expected '{}'` (a MIDDLE
placeholder absorbs `';' at 'string`). One-word `zzqq` mutations of 265 accepted prose substrings: head 100%,
middle 61%, tail 100% refused. Static phase 11.4 -> 15.7 s (loaded machine).

Question as asked 2026-11-18 (answered by the RULED 2026-12-05 paragraph below): (1) keep the literal reading and re-pin ~370 legs so they end on literal text, or (2) let
an end placeholder absorb one value atom (number, identifier, quoted name, type spelling; no free prose) while the
substring must still contain a literal run with letters - refuses the `{} {}` / `{}, {}` / `{}.{}` probes, keeps
`got 1`. Either way probe 4 needs a middle rule too (a placeholder may not absorb a quoted span with spaces).

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; SPIKE - the 2026-11-18 attempt measured above - then DEFAULT;
proposed 2026-11-23, narrows the 2026-11-18 maintainer ruling "anchor BOTH ends on literal text"): option
(2). An END placeholder may absorb exactly one value atom (number, identifier, quoted name, type spelling), never
free prose; the substring must still contain a literal run with letters; a MIDDLE placeholder may not absorb a
quoted span containing spaces (probe 4). Measured basis: the literal reading refuses 386 legitimate substrings in
183 fixtures, 365 of them only because they end or start in a runtime value. Rejected: re-pinning ~370 legs (they
would stop asserting the value the diagnostic printed). Test consequence: 4/4 nonsense probes refused, the 3
relayed-clang legs re-pinned as ruled, no other leg edited.

## Attempt 2026-12-05 (box 19 LINTANCHOR, Claude Haiku; not landed - option 2 as worded refuses 972 legs, NEEDS RULING on scope)

Implemented option 2 literally (end placeholder = one value atom, literal run with letters, middle placeholder may not absorb a
quoted span with spaces). Patch + classify / mutate / timing scripts: scratch/repro_keep/lintanchor/ (main checkout). Probes 4/4
refused. Corpus: 972 failing legs over 586 distinct substrings - 514 refused ONLY by the end-atom rule because the end placeholder
absorbs multi-word runtime text (`...: it is declared const`, `anonymous struct in 'X.Y'`), which the 2026-11-18 measurement counted
as "value at the end" but which is free prose by the ruling's atom list; the rest are middle-rule refusals and index misses (e.g.
`narrows in list-initialization`, a plain literal assigned to lastError, not a format call - the index must learn non-format
diagnostic literals). Relayed-clang legs: many more than the 3 named (7+ `invokes a deleted function` in
err_cpp_deleted_rvalue_converting_ctor.cb alone). Mutation (300 zzqq): head 94.7%, middle 79.0%, tail 83.0% refused. Static phase
18 s -> 69 s (rechecking rules at every absorption step; needs a linear matcher).
Question for the maintainer: (a) widen the end rule to "one placeholder expansion whose text matches what the format argument can
print at that site" (e.g. allow multi-word text when the placeholder's argument is a message / reason string), or (b) re-pin the ~514
legs to end on literal text, or (c) drop the end rule and keep only the middle rule + literal-run-with-letters (probe 4 needs only
the middle rule). Also: which relayed-clang legs are in scope.
