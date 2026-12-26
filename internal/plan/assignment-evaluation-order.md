# Evaluation order of assignment: right operand first

Status: PLANNED, HELD for the maintainer (ruled 2026-12-16 by the delegated Fable ruling run, veto open): it changes the result of
programs that work today. No code landed; a first attempt for C++ targets was dropped, see "Attempt 2026-12-16". Issue: `internal/issue/p3/cpp-class-assignment-false-refusals.md` item 7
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
