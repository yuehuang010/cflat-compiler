# icomparable-documented-but-missing

`IComparable<T>` is documented in interfaces.cb but does not exist.

Found by the box 19 Opus scout (SCOUTGEN), 2026-12-06, on master 9e1e9910c; reproduces on the unmerged stack186 exe.

- Type: doc / stdlib gap
- Severity: LOW

doc/LANGUAGE.md:1074 (`T maxOf<T>(T a, T b) where T : IComparable<T>`) and :3903, and internal/stdlib-reference.md:19 list `IComparable<T>` in `interfaces.cb`; with `import "interfaces.cb";` a use fails `cannot find the interface 'IComparable<Ver>'`. Needs a maintainer pick (p4-style surface): add `IComparable<T>` to core (C# `CompareTo` shape) or drop it from both docs.
