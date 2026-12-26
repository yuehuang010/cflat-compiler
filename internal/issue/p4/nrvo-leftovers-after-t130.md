# NRVO leftovers after T130 (named return of a struct with C++ fields)

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): the object is always valid, with an extra move or copy; for the refused calls run the side effect in its own statement first.

PRE-EXISTING (T130 review 1, 2026-10-12). T130 builds a returned function-scope local in the sret
slot when every return names it. T224 (2026-10-14) landed the single-local cases and T228
(2026-10-15) the several-candidate cases below; what remains is listed under "Still open".

## Landed (T224)

- A local in a nested block, or one that shadows an outer name, that every return names is built
  in the sret slot (scope-resolved candidate; legs Test/test_cpp_interop.cb 13026-13035).
- `construct_at(slot, f(args))` with ONE call returning the C++ class builds the result in the
  slot (0 moves, 0 extra dtors; leg 13038).

## Landed (T228)

- Several candidates (clang's rule): a local is built in the sret slot when every return inside
  its live range (after its declarator, in its scope) names it. Candidates may share the slot
  because their live ranges cannot overlap. Shapes: disjoint blocks, `H a; {H z; if (c) return z;}
  return a;` (z elided, a moved), `H a; if (c) return a; H b; return b;` (b elided, a moved), same
  scope with both returned (neither elided), switch arms, shadowing, loops, throws. Oracle counts
  match clang++ -std=c++20 for every shape; legs Test/test_cpp_interop.cb 13041-13059.

## Landed (T240)

- `construct_at(slot, T(args))`, `construct_at(slot, (f(args)))` and `construct_at(slot, (T(args)))`
  build the C++ class in the slot (clang 1 ctor / 0 dtor); a template converting constructor keeps
  its value (30, not a moved 31). Legs Test/test_cpp_interop.cb 13060-13065.

## Landed (BRACEELIDE)

- BRACEPRV order rule: a later element reading a scalar or pointer stack local by bare name (or a
  construction from literals and such reads) no longer keeps an earlier element eager when no code
  that ran before took the local's address (IR uses are plain loads/stores, no enclosing loop, no
  goto) and earlier elements name it only as a direct by-value argument. `{ BS(k, 1), k }`,
  by-value parameters, `{ mk(k), k }`, `{ mk(BS(2).v), BT(t), 2 }`: clang counts. Legs
  Test/test_cpp_interop.cb 13616-13623.
- BRACECALL: a call whose arguments are calls or temporaries (`{ mk(g()), 1 }`, `{ mk(S(2).v), 1 }`,
  sole element `{ mk(g()) }`, leg 13632) is captured; `char* const*` parameters spell every const level on the
  wrapper and the callable, so leg 13615 is clang parity (1001). Legs 13624-13626.
- A call fed temporaries or nested calls initializing a CFlat struct field or a CFlat array element
  of a C++ class builds in the slot (`W w = { e = rb(CV(1)) }`, `CV[2] a = { rb(CV(1)), rb(CV(2)) }`,
  C++ callees alike): clang born 2 / 4, master 3 / 6 and value 2 / 23 for a mutable-copy class.
  Legs 13627-13631.

## Still open

COPYCOUNT (2026-11-24) measured every cell unchanged and left them: side / addr / global need an ownership or
escape-proof rule, loop / loopk a declared-in-loop-body proof, cfcallee is a CFlat callee inside a C++ wrapper, fp
failed once (CxxThinFunctionPointerSpelling cannot spell a nested function-pointer parameter).

1. Order rule declines, measured 2026-11-19 (clang 1001 for all; fix 1012):
   - `{ mk(1), side() }` (leg 13611 pins it) and `{ mk(BS(note(3)).v), note(4) }`: a later element
     with a side effect; parity needs the later element evaluated inside the wrapper in order.
   - the local's address was taken earlier (`int* pk = &k;`), the local is a global, or the brace sits
     in a loop (k declared in the loop body would be provable; not done).
2. Paren-aggregate `CM l = CM(S(5), 3);` with `struct CM { S c; int k = 9; };` (see cpp-paren-aggregate-prvalue-member-move.md).
3. A function-pointer parameter, `{ mkfp(f), 1 }` with `BS mkfp(int (*)(int))`: fix = master 1012, clang 1001
   (BRACEELIDE review 1).
4. A CFlat callee taking a C++ class by value as a C++ aggregate element, `Outer o = { rb(BS(1)), 1 }`:
   clang 2002, fix 2013 (the capture takes scalar and pointer parameters only).

## Deferred, out of scope

- Pre-existing: `Q(Q(mk(6)))` picks the outer copy ctor; clang is `6/1/0/0/0`, construct_at on the fix is `106/2/1/0/1`, and master is `1206`.

T224 review 1 notes: clang's rule fits all four multi-candidate oracle shapes - a variable is elided when
every return inside its scope, after its declaration, names it (no maintainer decision needed; it is
clang parity). (By-value argument temp extra move fixed by T231.)
- (T240 review 1, pre-existing; repros scratch/repro_keep/t240_rev/) base-class slot with a derived ctor
  `construct_at(bslot, D(3))`: 4/3, clang 3/2 (extra copy before the slice).
  `construct_at(ps, MkP(3))` with ps a CFlat struct pointer is refused "cannot assign a struct value to a pointer
  variable" (master too).

## Box 18 AGGELIDE 98b1f320e (2026-11-28)

Closed: "Still open" item 3 (function-pointer parameter `{ mkfp(f), 1 }`, C++ / CFlat function / non-capturing lambda /
function value: 2/1001 = clang; the wrapper takes the callable as `void *`) and item 4 (CFlat callee taking a C++ class by
value as an aggregate element, `{ rb(BS(1)), 1 }` 2002 = clang; the prvalue temp is passed by address when the target ABI
has the caller destroy params - MS ABI keeps the eager path). Still open: items 1 and 2; `rb(lv)` / `rb(move lv)` (no prvalue
temp); `{ C(3), rb(C(1)), 1 }` order rule; `CHHolder{ CHolder(mkfp(inc)) }` (function-name arg in the nested capture);
`mkhi(int (*)(int (*)(int)))` not importable. Pre-existing (review): `rv.UNC u{ rv.mknc(5) }` deleted copy/move by-value
param refused (clang 5/2002); `{ keep(C(1)), 1 }` with a moving callee 22/2024 (clang 12/2013); interface `{ ip.rb(C(1)), 1 }`
not captured 12/2013 (clang 2/2002). Corpus scratch/repro_keep/aggelide/.

## Box 18 AGGELIDE2 98b1f320e (2026-11-28)

Closed (= clang): interface callee as an aggregate element `{ ip.rb(C(1)), 1 }` 2/2002 (CallInterfaceMethod captures into the
brace wrapper; receiver not a temporary, not `?.`); a moving CFlat callee `{ keep(C(1)), 1 }` 12/2013; a deleted copy/move
by-value param `UNC u{ mknc(5) }` / `= { }` 5/2002 (the capture targets the by-value class every one-arg ctor shares, only when
the call returns exactly that type); a function name inside the nested capture `CHHolder{ CHolder(mkfp(inc)) }` 12/1012.
Still open (master-equal): a method call as the SOLE element `Holder h = { r3.rb(C(1)) }` / `{ ip.rb(C(1)) }` 12/2013 vs
clang 2/2002; a CFlat / interface callee nested in a ctor argument `CHolder(rb(C(1)))` / `CHolder(keep(...))` /
`CHolder(ip.rb(...))`; a lambda / function-pointer variable in a nested ctor argument (26/1023, 22/1023 vs 16/1012, 12/1012);
a plain call `ncv(mknc(5))` with a deleted copy/move param refused (clang 5/1001); a receiver that is a call
`getI(ra).rb(nt(3))` not captured; `{ ip.rb(C(1)), setg(50) }` not captured (11/2013 vs 1/2002). Corpus
scratch/repro_keep/aggelide2/.

## Box 18 AGGELIDE3 98b1f320e (2026-11-28)

FIXED (the four AGGELIDE2 residue items): a method call as the sole brace element through a variable root's CFlat struct /
interface type; a CFlat / struct-method / interface callee nested in a C++ ctor argument (first argument of the first
element only, so order is unchanged); a capture-free lambda or never-address-taken function-pointer local into a
function-pointer parameter; a call returning a non-movable class into a deleted-copy by-value parameter is made by the
generated C++ wrapper in the argument position. Review rounds widened it: the captured callee may take a class temp, a
class lvalue by value (only when every later argument is quiet - a literal, a quiet construction or a plain variable read;
otherwise refused as on master, guard blocks in Test/errors/err_cpp_unbound_mixed_conditional_nonconst_lref.cb) or by
reference; immovable siblings run in source order; an implicit-`this` same-struct method callee, arity-filtered overloads
and a capture-free lambda in a method body. A free function is no longer hidden from the capture plan by a same-named
CFlat method outside its own bodies. Legs 13701-13707. Still open (master-equal): q4 `nnv(pass(mknn(4)))` refused (needs a
capture nested in a capture; clang 5/2002/745); o7 function-pointer local read in a loop (246/2046 vs clang 136/2024, loop
read rule); `rb(lv)` with an lvalue argument 112/2113 vs 102/2102; `fp` whose address was taken earlier 22/1023 vs 12/1012;
a later argument with side effects / a variable read (`ncv2(mknc(5), side())`), a second element with side effects (243/4048
vs 133/4026), a class temp in a later element; a static method alone, a C++ base method; class lvalue by value with a
writing later argument (refused, clang accepts). Corpus scratch/repro_keep/aggelide3/.

## Box 19 AGGELIDE4 landing (2026-11-28)

FIXED: a captured call nested in a captured call goes through its own free wrapper (`nnv(pass(mknn(4)))`, was refused);
`rb(lv)` / `ip.rb(lv)` copy a class lvalue once at the capture (never into an inferred sink); later brace elements are
captured in order when every earlier element is wrapper-built (C++ class calls run in the wrapper); a function-pointer
local whose address escaped is read in place when nothing can run before the brace - legs 13708-13712.
Still open (master-equal): a later element that builds a class CONSTRUCTION argument (`CHolder(rbn(C(1)))` second) stays
uncaptured with extra copies (building it in the caller ran the constructor ahead of earlier elements - review r1); a
later argument with side effects after a nested capture stays refused (e1_side); earlier element not captured (o_side_first);
a C++ callee or class lvalue in a later element; interface receiver read in the caller; generic and function-value callees
make one extra copy; win64 IR check not runnable here (the l11 probe fails on both). Corpus scratch/repro_keep/aggelide4/.
