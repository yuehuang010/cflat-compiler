# istring-interface-local-reassign-abort

Residue of box 19 ISTRTMP (8c40a467a, landed 2026-12-06; closed p2 class-temporary-as-istring-never-destroyed), from the ISTRTMP
report. Pre-existing on master.

- Type: crash (SIGABRT, double free / free of a stack box) + two leftover leaks
- Severity: MEDIUM (item 1), LOW (items 2, 3)

1. CLOSED (Box 19 ISTRLOCAL 8c40a467a, landed 2026-12-06: produced temp heap-boxed and owned by the local; moves/conditional moves
   balanced). Residue not filed: a class-scope operator new shape still aborts; a borrowed-start local reassigned in a loop leaks;
   global/static IString reassign runs no dtor. Was: Reassigning an interface local that was initialized from a class temporary aborts at scope exit: the reassigned local deletes a
   stack-boxed temporary.
```cflat
import "cruntime.cb";
int dtors = 0;
class T : IString { int v = 0; T(int x) { v = x; } ~T() { dtors++; } string ToString() { return "T{v}"; } };
T make(int x) { T t = T(x); return t; }
extern int main()
{
    { IString s = T(1); s = make(2); } printf("reassign=%d\n", dtors); dtors = 0;
    return 0;
}
```
Today: SIGABRT at the closing brace. Expected: `reassign=2` (each object destroyed once).

2. CLOSED (Box 19 ISTRFIELD 13ff3daa5, landed 2026-12-07: __strconcat never retains, stores into a frame-local array
   element are tracked through the slot). Residue not filed: one field-returning IString implementor makes every IString
   dispatch retaining. Was: A `ToString` that reads a pointer-holding field (`"T{v}{name}"` with a `string name` field) is judged as retaining the receiver
   (the field buffer goes into `__strconcat`'s pointer array and the result is returned), so the class temporary is still not
   destroyed - same as master, safe direction (leak).
3. Function-pointer `IString` parameters (unknown callee) keep master's behaviour: the temporary is not destroyed.
