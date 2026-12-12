# self-recursive-lambda-crashes

Self-recursive `Lambda` and a call through an unassigned `Lambda` crash with no diagnostic.

Found by the box 19 Opus scout (SCOUTGEN), 2026-12-06, on master 8101973c9; reproduces on the unmerged stack186 exe.

- Type: crash (exit 138 SIGBUS)
- Severity: MEDIUM

`fib = (int n) => { ... fib(n - 1) ... }` captures `fib` by value while it is still null, so the inner call jumps through a null closure. A call through a default-initialized `Lambda<int()> f; f();` crashes the same way. Needs a ruling on the surface: (a) capture of the variable being assigned is by reference / refused with a diagnostic, (b) calling a null Lambda traps with a message like a null function pointer. Compare C++ (`std::function` empty call throws bad_function_call; recursive lambda needs explicit self capture) and C# (recursive lambda via a declared-then-assigned local works because capture is by reference).

Repro (l13.cb):
```c
extern int main() {
    Lambda<int(int)> fib;
    fib = (int n) => { if (n < 2) return n; return fib(n - 1) + fib(n - 2); };
    printf("fib=%d\n", fib(10));
    return 0;
}
```

Repro (l15.cb):
```c
extern int main() { Lambda<int()> f; printf("%d\n", f()); return 0; }
```

Expected `fib=55`; l15: a diagnostic (compile or runtime), not SIGBUS.
