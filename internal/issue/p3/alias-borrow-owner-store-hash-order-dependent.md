# Owner-side field store refused while an `alias` borrow of the container exists (hash-order dependent)

Severity: p3 (false refusal; result can differ by platform). Found 2026-12-11 reviewing the Windows fix pass (WINRT).

```cflat
struct V { int id = 0; string s = default; };
extern int main()
{
    array<V> a = new V[2];
    alias array<V> r = a;
    a[0].s = "x";       // master (macOS): "cannot assign owning field 'V.s' through 'alias' borrow 'a'"
    return 0;
}
```

Same with `alias Box rb = b; b.items[0].s = ...` and `b.at(0).s = ...`. Without the alias local the store is accepted
(Test/test_list_ownership.cb). The store is through the OWNER, so it should be accepted.

## Root cause

`alias array<T> r = a` shares a's alloca. `RejectStoreIntoBorrowedField` (cflat/MainListener_NewDeleteMove.cpp) reaches
`AliasCallSlotMayBeBorrowCopy` -> `FindVariableByStorage`, which walks an `unordered_map` and returns `r` or `a` by hash
order. The Windows fix pass (WINRT) made the BORROW side (`r[0].s = ...`) reliable by checking the named root first; the
owner side still depends on the storage walk, so it may be accepted on one platform and refused on another.

## Fix direction

When the named path root (FieldPathRootName + FindInnermostNamedVariable) is an owning local that is not an alias-borrow
binding, settle the store as legal before the storage walk. Then audit the other FindVariableByStorage callers for slots
shared by `alias` bindings.
