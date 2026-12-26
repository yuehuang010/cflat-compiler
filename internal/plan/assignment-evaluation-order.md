# Evaluation order of assignment: right operand first

Status: PLANNED, hold lifted 2026-12-24 (ruled 2026-12-16 and confirmed 2026-12-24 by the delegated Fable ruling runs, veto open). It changes
the result of programs that work today; see "Ruling 2026-12-24". No code landed; a first attempt for C++ targets was dropped, see "Attempt 2026-12-16". Issue: `internal/issue/p3/cpp-class-assignment-false-refusals.md` item 7
(ruling text, probe and measured traces are there).

## Ruling

Every assignment operator (`=`, `+=` and the rest) evaluates its RIGHT operand completely, then the destination expression
(index, receiver, call), then drops the old value and stores. One order for C++ class targets (clang, C++17) and native targets
(bridge transparency: a use site does not know CFlat from C++). Binary operators and call arguments stay left to right.

## Where it stands

Master f68c2f7cd evaluates the destination first everywhere: `arr[f()] = g()` traces 12, clang++ -std=c++20 traces 21.

## Phases

1. C++ targets (operator= on a C++ class, C++ reference results, the prvalue-destination path), in the same run as phase 2.
2. Native targets: index, field-through-call, pointer and compound destinations in MainListener assignment handling; the fix
   run first lists every Test/ leg whose value changes (order-sensitive traces, drop-old counts) and reports the list.
3. doc/LANGUAGE.md gains the order as one line; legs in an existing operator fixture pin `idx / fld / cmp / ptr = 21`.

## Attempt 2026-12-16 (dropped, never landed)

The run kept the parse order (destination, then right side) and moved the destination's already emitted instructions behind the
right side. That works only when the destination is straight-line code in one block, so it reordered calls to `noexcept` C++
functions and left every other C++ call (an `invoke` with an unwind edge), `element(idx())`, `map[key()]` and a member of a
prvalue in the old order. An order that depends on `noexcept` is worse than one wrong order everywhere. Do not retry it: parse the
right operand before the destination expression in the AST walk, for every target kind, and resolve what the right side needs from
the destination (expected type, overload target) without emitting code. Measured before / after on that attempt: `lhs() = rhs()` LR
-> RL; `element(idx()) = rhs()` ILR -> ILR (clang RIL); `m[key()] = rhs()` KR -> KR (clang RK).

## Open questions

- Order among the destination's own sub-expressions (`a[f()][g()] = h()`): not ruled; keep left to right inside the destination.
- `x = move x` and overloaded CFlat `operator[]` setters: measure before phase 2 lands.

## Ruling 2026-12-24 (hold lifted, open questions closed)

RULED 2026-12-24 (Fable, delegated by the maintainer; PARENT MEANING C++17 + COMPILER SAFETY; veto open): CONFIRMED - right operand first for every
assignment operator, native and C++ targets alike. The safety reason decides it over C#'s left-first order: today the destination
address is computed before the right side runs, so `l[i] = grow(l)` stores through an address the right side may have freed; with
the right side first no destination address is held across user code. Changes a running program: yes, when both sides have side
effects (`a[f()] = g()` and `a[f()] += g()` trace RL, were LR); no program is refused. Open questions: (1) the destination's own
sub-expressions stay left to right (`a[f()][g()] = h()` runs h, f, g - C++17); (2) `x = move x` is unchanged - measured on master
3d918ddb8: the value survives (v = 3) and one destructor runs on the zero state (2026-10-31 ruling); (3) a CFlat `operator[]`
setter follows the same order: right side, index, then the operator call. Test consequence: phase 3 legs `idx / fld / cmp / ptr =
21`; the fix run lists every Test leg whose trace or drop-old count moves BEFORE editing. Plan first (parse order, both target kinds).
