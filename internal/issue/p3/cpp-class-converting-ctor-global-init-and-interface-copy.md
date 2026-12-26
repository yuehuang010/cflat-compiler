# Interface call: a C++ class field of a prvalue is copied, a conditional holder is refused (residue)

Item 1 of this file (converting initializers of file-scope C++ class globals) landed in box 23 (GLOBCXX, fac74be99,
plan internal/plan/global-dynamic-initializers.md phase 2).

Left from GLOBINIT (2c561d55b), where an interface call with a CFlat struct prvalue holding a C++ class field
(`ih.n(mkH(fp))`) began to pass the owned call result in place:

- `ih.n(mkO(fp).h)` copies the field where clang moves it (values right, one extra copy).
- `ih.n(c ? h : h2)` with named holders is refused "must have addressable storage".
