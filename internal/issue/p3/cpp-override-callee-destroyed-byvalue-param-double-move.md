# CFlat call into a C++ callee-destroyed by-value class parameter skips the move ctor

The [cpp] override half is fixed. OVRMOVE (2026-11-19) and then OVRDBL (box 19, 5d2843616) did it:
C++ dispatch into an override now enters a cloned body entry that does not destroy the parameter
(`CloneOverrideBodyKeepingParams`, gated per override by `CxxOverrideHasNonDestroyingEntry`). The
repro below now gives 108/1/0/2, matching clang. The T331 33101/33102 and T340 34003 Windows pins
were removed in the same change.

## FIXED (box 23 TRITEMP, 090a0354b): caller side

Every register-passed class value has one owner: `sink(move x)` runs the move constructor like clang, a named argument is copied,
a `?:` / `?.` / call result is handed to the callee right before the call, also when a later argument's constructor throws, and a
`std::function` returned from C++ takes a named variable. Legs: "TRITEMP" in Test/test_cpp_interop_bridge.cb.

## Also left (pre-existing)

- FIXED (box 23 OVRGIVE): `override rv.T give(rv.T r) { return r; }` crashed the compiler; the thunk now
  gives the body a temporary result slot, also for alignas and empty classes.
- FIXED (box 23 CLOABI, d0f3b84ea): a lambda or named function handed to C++ as a thin pointer with a register-passed class
  (`[[clang::trivial_abi]]`, or a trivial copy and destructor with a user `operator=`) crashed, and a C++ function pointer called
  from CFlat read garbage. Thin pointers now use clang's convention per slot; fat closures keep the CFlat one.
- OPEN, refused with a located error: a capturing closure with such a class in its signature passed to `std::function` (needs a
  thunk that carries the environment), and a named function whose signature the C++ header registered as a callback.
- OPEN, exceptions only: a throwing function value that returns such a class destroys it once too often (as before CLOABI; not
  re-measured after TRITEMP).
- OPEN (found 2026-12-22, any class with a destructor): a `[cpp] struct` constructor with a by-value class parameter. The generated
  C++ constructor passes a copy to `__cflat_ctor_*`, whose body never destroys it; with an ordinary class the body reads a dead object:
  ```cflat
  [cpp] struct D : tt.Vb { int k = 0; D(tt.T u) { k = u.get(); } };   // tt.Vb: any polymorphic C++ base
  D d = D(tt.mk(3)); int v = d.k;   // clang 3; trivial_abi T: 3 but one T leaks; ordinary T: garbage
  ```
- Quality: for a callee-destroyed but trivially destructible class (every POD class on MS ABI),
  `CloneOverrideBodyKeepingParams` clones an identical body. Reusing the original would avoid the
  duplicate.

## MS ABI scope (inferred from clang Sema, not measured)

Under the MS ABI, clang's `isParamDestroyedInCallee()` is true for EVERY record, trivial ones
included. So on Windows the TRITEMP hand-over above applies to every by-value class argument passed to
C++, not only `trivial_abi` ones.
