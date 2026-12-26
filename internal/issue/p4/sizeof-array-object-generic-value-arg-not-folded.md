# sizeof of a local / field path / pointer object does not fold in a generic value argument (residue after SIZEOFARR)

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): the common objects fold; the rest is an error, never a wrong size, and a named constant does the same job.

Severity: p3 LOW (false refusal). Found by SCOUTARR scout 2026-12-07. Box 19 SIZEOFARR (f71830dec, 2026-12-07) folds
`sizeof(object)` for globals (also declared after the use) and nested-array globals; the main pass folds only when the
ForwardRefScanner folded the same node to the same size. Legs: Test/test_basic.cb (sizeof object generic value legs).

## FIXED (box 22 SIZEOFGV)

Local arrays, pointer objects, implicit-this fields and `sizeof(src[0])` / `sizeof(loc[0])` fold in both passes
(ScanTimeEnclosingLocalType rebuilds visible locals from earlier declarations; indexed operands resolve). Still refused
below: struct-typed objects, dotted field paths (`sizeof(q.a)`), generic `T[3]` locals - the scanner has no struct
field lists / layouts (fields=0) and no struct-typed globals at scan time; needs scan-time struct layout.

## FIXED (box 22 SIZEOFST): local struct objects and field paths

The scanner records plain aggregate layouts (members, fixed-array extents) at shell pre-registration, so `sizeof(s)`,
`sizeof(s.a)`, nested fields, array-element fields and alignas structs fold for LOCAL objects (one instance, value =
runtime sizeof). Still refused: global objects / fields, parameters, generic struct instances, unions.

## FIXED (box 22 SIZEOFGLB): global objects and parameters

Global struct / pointer / field / nested-field objects and by-value / pointer parameters fold (parameter before global,
local shadows kept; nullable `S?`, views `T[]` and `S?[N]` globals fold their runtime size - `S?[2]` folded 48 on master,
now 16; value = runtime sizeof). Still refused: fixed-size array parameters (rejected before folding), generic
struct instances, unions, `int[]` views, C++ classes with vtables.

## Open (still refused with "value argument ... does not fold to an integer", same as master)

```cflat
struct Q { int[4] a = default; };
Q q = default;
struct Buffer<int N> { int[N] items = default; int capacity() { return N; } };
struct B<int N> { int[6] items = default; int f() { Buffer<(int)sizeof(items) / 4> b = default; return b.capacity(); } };
extern int main()
{
    int[4] loc = default;
    Buffer<(int)sizeof(q.a) / 4> x = default;   // field path on a global: refused
    Buffer<(int)sizeof(loc) / 4> y = default;   // local: refused
    return 0;
}
```

Also refused: a pointer object, an implicit-this field inside a method (`sizeof(items)` above), a `T[3]` local in a generic
body, struct-typed objects, `sizeof(src[0])`.

## Fix direction

Teach the ForwardRefScanner to resolve these operands (scan-time locals, field paths, implicit-this field via the
FindImplicitThisField outStruct/outIndex out-params - NOT its return value, which is the `this` argument) so both passes
fold the same size. Never fold in the main pass alone: an instantiation the scanner did not register gives "cannot find
the type 'B<8>'" (SIZEOFARR r1 review).
