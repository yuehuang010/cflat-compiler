# Interface call: a C++ class field of a prvalue is copied, a conditional holder is refused (residue)

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): one harmless extra copy, and a `?:` between two named holders in an interface call can be written as an `if`.

Item 1 of this file (converting initializers of file-scope C++ class globals) landed in box 23 (GLOBCXX, 1e7642d5b,
plan internal/plan/global-dynamic-initializers.md phase 2).

Left from GLOBINIT (2c561d55b), where an interface call with a CFlat struct prvalue holding a C++ class field
(`ih.n(mkH(fp))`) began to pass the owned call result in place:

- `ih.n(mkO(fp).h)` copies the field where clang moves it (values right, one extra copy).
- `ih.n(c ? h : h2)` with named holders is refused "must have addressable storage".
