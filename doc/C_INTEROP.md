# C Interop

> Part of the CFlat documentation set. See [`LANGUAGE.md`](LANGUAGE.md) for the language reference.

CFlat links against C in two ways: it can **compile your own `.c` source** (via `clang-cl`, merged by `lld-link`), or **bind a prebuilt library** by extracting its header and linking its import lib. Both require `-o` (linking is what merges the C side into the final image).

The bundled `clang-cl.exe` / `lld-link.exe` are deployed next to `cflat.exe`, so C interop is self-contained and needs nothing on `PATH`.

## Table of Contents

- [Compiling a `.c` File (auto-extern)](#compiling-a-c-file-auto-extern)
- [Importing a Program (`import program`)](#importing-a-program-import-program)
- [Binding a Prebuilt C Library (`import package`)](#binding-a-prebuilt-c-library-import-package)
- [Passing a CFlat function as a C callback](#passing-a-cflat-function-as-a-c-callback)
- [Binding via vcpkg (`import package-vcpkg`)](#binding-via-vcpkg-import-package-vcpkg)

---

## Compiling a `.c` File (auto-extern)

A `.c` input is treated as **real C** - it is compiled by clang, not parsed by the CFlat parser. When you bring one in, the compiler runs clang's AST dump and **auto-registers an `extern` for every externally-linkable function the `.c` defines**, so no hand-written prototypes are needed:

```c
// util.c  (real C, compiled by clang)
//   int c_add(int a, int b)  { return a + b; }
//   int c_square(int x)      { return x * x; }

import "util.c";          // auto-externs c_add / c_square

extern int main()
{
    if (c_add(40, 2) != 42)  return 1;
    if (c_square(7) != 49)   return 2;
    return 0;
}
```

Bring a `.c` in either via `import "util.c";` (resolved through the import search dirs) or as an extra positional input on the command line:

```bash
cflat.exe app.cb util.c -o app.exe
```

Hand-written `extern` declarations still work and take precedence over the auto-generated ones:

```c
import "util.c";
extern int c_add(int a, int b);   // explicit; first-writer-wins
```

Auto-extern covers the scalar+pointer subset of the extern ABI (`int`, sized ints, `float`/`double`, `bool`, pointers including `void*` and opaque structs). C `long` maps to 32-bit (Windows LLP64); `long long` maps to 64-bit. Pointer-to-pointer-to-pointer is skipped (run with `-v` to see what was skipped).

**Struct-by-value** is supported: when clang's AST dump exposes a `struct Foo { ... };` decl, cflat auto-registers `Foo` as a CFlat struct type (matching C field layout) and lowers calls that take or return `Foo` by value per the Win64 / Win32 MSVC ABI. Sizes `1, 2, 4, 8` bytes are coerced into an integer register (`i8`/`i16`/`i32`/`i64`); other sizes go through `byval` pointer (parameter) or hidden `sret` pointer (return). On Win32 the byval slot is reported at `align 4` to match the cdecl 4-byte stack alignment. Unions by value are not yet supported.

> A `.c` means real C. CFlat fixtures that historically used a `.c` extension now use `.cb`.

## Importing a Program (`import program`)

`import program "file" as Alias;` pulls another file's `main` in as a [`program`](LANGUAGE.md#program-keyword) - the imported entry point runs on its own managed thread. The file can be either a `.cb` or a real `.c`:

```c
import "list.cb";
import "thread.cb";

import program "worker.cb"        as Worker;   // CFlat main
import program "hello_program.c"  as HelloC;   // real C main(int argc, char** argv)

extern int main()
{
    HelloC h;
    list<string> args;
    args.add("" + "a");
    args.add("" + "b");

    h.run(args);
    h.WaitForExit();
    return h.exitCode;   // 2  (C main returns argc)
}
```

The imported program exposes the same synthetic fields as a normal `program` (`exitCode`, `onStdout`, ...). A C `main(int argc, char** argv)` is wired into the program runtime just like a CFlat `main(move list<string> args)`.

## Binding a Prebuilt C Library (`import package`)

Unlike a `.c` (which cflat *compiles*), a prebuilt library (libcurl, zlib, ...) is consumed by extracting its **header** and linking its **import lib**. The source declares *what* to bind; the CLI (or inline clauses) supply *where* the machine-specific files live, keeping absolute paths out of source.

```c
import package "curl/curl.h";                                   // header only
import package "curl/curl.h" lib "libcurl.lib";                 // + one import lib
import "windows.h" lib { "user32.lib", "gdi32.lib" };           // + several import libs
import package "curl/curl.h" lib "libcurl.lib" define "CURL_STATICLIB" define "FOO=1";
```

- The header is resolved against the `--c-include` roots. A bare `import "curl/curl.h";` (any `.h/.hpp/.hh` extension) routes to the same path. The inline `lib` / `define` clauses work on this bare header form too - `import package` is only required when you also need an `as` alias-free header without a `.h` extension.
- The inline `lib` clause names the import library (or libraries) to link, and applies to that line only. Use the brace form `lib { "a.lib", "b.lib" }` when one header fans out to several import libs (common for `windows.h`). Resolution: a library that ships **beside the importing `.cb`** is linked by path (the Conan/vcpkg layout); a bare **system lib name** that is not found there (e.g. `user32.lib`) is passed through to lld-link, which resolves it against the system lib search paths - the same Windows SDK lib dir cflat already discovered to find the header. So `lib { "user32.lib", "gdi32.lib" }` needs no `--c-lib` and no absolute paths.
- One or more inline `define` clauses add preprocessor defines scoped to that header's AST dump, appended on top of the CLI `--c-define`. `lib` and `define` are soft keywords and must come after the string, `lib` before `define`.

The compiler AST-dumps a stub that `#include`s the header and registers the externally-linkable function **declarations**, **enum constants** (as bare globals, matching C's flat enum scope - `CURLOPT_URL`, not `Type.CURLOPT_URL`), file-scope **`static` variables** (one private copy per CFlat program, as C gives each includer; a `const` scalar folds like an enum constant), and the header's **struct / union types**. A `typedef struct tag { ... } Name;` is usable under either name - the tag (`tagMSG`) or the typedef (`MSG`):

```c
import package "cinterop/mathlib.h" lib "cinterop/mathlib.lib" define "ML_EXTRA";

extern int main()
{
    if (ml_add(40, 2) != 42)            return 1;   // plain function
    if (ml_sum(4, 10, 20, 30, 40) != 100) return 3; // variadic
    if (WHITE != 100)                   return 4;   // enum constant
    if (EXTRA_FLAG != 7)                return 6;   // gated by the inline define
    return 0;
}
```

A source-location filter keeps only **functions / enum constants / macros** declared under the `--c-include` roots / the header's own directory, so the transitively-included SDK/CRT API surface is excluded. **Structs are an exception**: an in-scope struct often embeds a struct defined in a sibling SDK directory by value (e.g. `MSG` contains a `POINT`, which lives in the SDK `shared/` dir), so the compiler additionally registers the transitive by-value dependency closure of the in-scope structs. You therefore get `MSG`, `RECT`, `POINT`, `WNDCLASSEXA`, ... from `import "windows.h"` without hand-declaring them. **The Windows SDK `shared/` dir is another exception**: when the bound header sits in the SDK `um/` dir, the sibling `shared/` dir is treated as in-scope too (and vice versa), so the constants MSDN-style code reaches for immediately - `ERROR_SUCCESS` and the other `winerror.h` codes, `MAX_PATH`, HRESULTs like `E_FAIL` - fold without hand-transcribing. Variadics are supported. **Object-like `#define` constants are folded** and surfaced as bare globals (e.g. `WM_DESTROY`, `WS_OVERLAPPEDWINDOW`, `SW_SHOW` resolve to their numeric values), provided the macro body folds to an integer / float / string constant; a macro that does not fold to a constant (e.g. one that expands to a function name or token paste) is skipped. A folded integer macro keeps its **natural C type** (`((DWORD)-10)` registers as `u32`, not a width-guessed `i64`), so it passes to the corresponding API parameter without a cast, and a pseudo-handle cast macro (`HKEY_LOCAL_MACHINE`, `INVALID_HANDLE_VALUE`) folds to a `void*` constant. After a successful link, a sibling runtime DLL of each `--c-lib` is auto-copied next to the exe.

#### Macros: object-like and function-like

Both kinds come through, by two different mechanisms, and it is worth knowing which one you are getting.

- **Object-like** `#define NAME <expr>` is *folded to a constant* by clang and surfaced as a bare global with its natural C type (the paragraph above). If the body does not fold to an integer / float / string / pointer constant - it expands to a token paste, or to an expression over names CFlat does not have - the macro is skipped and the name simply does not exist.
- **Alias** `#define NAME OTHER`, an object-like macro whose entire body is a single identifier, is *bound onto whatever `OTHER` names*: a C function (`#define GetPerformanceInfo K32GetPerformanceInfo` makes `GetPerformanceInfo(...)` callable), an `extern` global (the alias shares the target's storage), a struct tag, a function-like macro (the alias becomes a second generic wrapper), or another alias - chains are followed. A body that still folds to a constant keeps the constant (`#define A B` where `B` is `#define B 100` gives `A == 100`). An alias to a name CFlat does not know is dropped silently, and an alias whose own name is already a declared function or global never shadows it.
- **Function-like** `#define NAME(a, b) <expr>` is *translated to a generic CFlat function*: `auto NAME<T0, T1>(T0 a, T1 b) { return (<expr>); }`. So `ListView_GetItemCount(list)`, `MAKEINTRESOURCE(id)` and the rest of the single-expression Win32 macro families are callable by name, with the argument types deduced at the call site, and there is no need to hand-transcribe them into raw `SendMessageW(...)` calls. Because the wrapper is a real function, the macro's arguments are evaluated exactly once - unlike in C, where a macro that names a parameter twice evaluates it twice.

A function-like macro is translated only when its body is a **single expression over known names**. It is dropped when the body contains any of: `##` token pasting, `#` stringizing, a line comment, a statement or a `{ ... }` block, a `,` outside a call argument list (the comma operator), a string/char literal glue, a hex float, or an identifier that is neither a parameter, nor an already-registered C function being called, nor an already-registered constant or global. Dropped macros are silent by default; run with `-v` to see `reject macro <NAME>: body uses unsupported tokens` for each one, and a `function-like C macros: N translated, M rejected` tally per header. A macro whose name collides with an existing function or global is skipped rather than shadowing it (`-v` reports `name already defined`).

One gap to be aware of:

- Because a translated macro is a **generic function**, it participates in overload resolution rather than in preprocessing. A macro that is only ever meaningful in a `#if` or that expands to a declaration has no CFlat equivalent and is dropped.

A C **function-pointer field** (e.g. `WNDPROC lpfnWndProc` in `WNDCLASSEXA`, or a slot in a COM `*Vtbl`) is registered as a **callable thin `function<...>`** carrying the field's real signature - a C callback slot is a single bare code address, the same 8 bytes a thin `function<T>` is, so the struct layout is unchanged. You can therefore **call straight through the field**: `obj->lpVtbl->Method(obj, ...)`. Storing a CFlat callback still works the familiar way - `wc.lpfnWndProc = (void*)WndProc;` - because a `void*` coerces into the thin slot; assigning the function by name (`wc.lpfnWndProc = WndProc;`) works too. See [Passing a CFlat function as a C callback](#passing-a-cflat-function-as-a-c-callback).

A **pointer-to-struct field** whose pointee is a known (registered) record keeps its **typed pointer** rather than decaying to `void*`. Combined with the callable function-pointer slots above, this makes a Windows COM interface usable **straight from its header** with no hand-modeled vtable: `import "d3d12.h";` then drive `ID3D12Device` through `dev->lpVtbl->CreateCommandQueue(dev, ...)`. The dual-mode SDK headers expose the explicit `<Interface>Vtbl` struct (a struct of function pointers) and the `{ const <Interface>Vtbl* lpVtbl; }` object struct in their C path, which is exactly what cflat parses (headers are extracted as C). A pointer to an *unknown*/opaque pointee still falls back to `void*`.

#### COM interfaces straight from a header

The explicit `dev->lpVtbl->CreateCommandQueue(dev, ...)` form above always works, but a thin COM interface - any struct whose **sole field is `lpVtbl`** (exactly the MIDL `{ const <Interface>Vtbl* lpVtbl; }` shape) - also gets **member-call sugar**: a vtable-slot name routes through `lpVtbl` and the receiver is passed as the implicit `this`. So the two lines below are equivalent:

```cpp
hr = dev->lpVtbl->CreateCommandQueue(dev, &desc, &iid, (void**)&q);  // explicit
hr = dev->CreateCommandQueue(&desc, &iid, (void**)&q);               // sugar (implicit this)
rt->Release();                                                       // sugar for rt->lpVtbl->Release(rt)
```

This is the same sugar used for [winmd-imported interfaces](WINMD.md#calling-consumed-interfaces---the-member-call-sugar) - one rule covers both header-imported and winmd COM, because both lower to the identical thin `{ lpVtbl }` shape. The single-field test is what separates a *consumed* interface (sugar: receiver injected) from an authored `[winrt]` object, which has additional fields and its own dispatch. Reach for the explicit form when the receiver is an rvalue with no storage (e.g. a freshly cast pointer), which the storage-based sugar cannot rewrite. See `example/COM/d3d11_cube_demo.cb` for a full pipeline written in the sugar form.

A **fixed-size array struct field** (e.g. `CHAR szExeFile[260]` in `PROCESSENTRY32`) is registered as an inline CFlat array, not decayed to a pointer, so the C ABI `sizeof` is exact - `sizeof(PROCESSENTRY32)` is 304, not the 40 a decayed pointer would give. Only positive integer extents become inline arrays; an incomplete `[]` still decays to a pointer, and a field whose element type cannot be mapped abandons the whole record (an opaque shell that errors on use - never a silent size change).

An **opaque forward-declared handle** (`typedef struct SDL_Window SDL_Window;` and similar - declared but never defined in the bound header, the universal C handle idiom used by SDL, `sqlite3_stmt`, libcurl's `CURL`, ...) is registered as an opaque, pointer-only type. You can therefore **name the handle**: `SDL_Window* w = SDL_CreateWindow(...)` reads like the C docs, instead of falling back to `void*`. The handle converts to and from `void*` with no cast in either direction, so existing `void*`-style code keeps working. Declaring one **by value** (`SDL_Window w;`) is a compile error ("incomplete layout - can only be used through a pointer"), exactly as for any other opaque shell. Only handles declared under the in-scope dirs are surfaced this way; a handle forward-declared in an out-of-scope system header still appears as `void*` in the signatures that use it.

#### Non-self-contained headers (grouped import)

Some headers are **not self-contained**: they use types (`HANDLE`, `DWORD`, ...) without including the header that defines them, relying on the translation unit having included a prerequisite first. The classic case is `tlhelp32.h`, which assumes `windows.h` was included before it. Bound on its own, clang cannot resolve the base types, drops every dependent function declaration, and the import fails with a loud diagnostic:

```
C header 'TlHelp32.h' does not compile on its own (unknown type name 'HANDLE'). It likely
needs a prerequisite header included first. Import them together as one group so they share a
single translation unit, e.g. import { "prerequisite.h", "TlHelp32.h" };
```

cflat has **no built-in knowledge** of which header is the prerequisite - that belongs in your source. Express the dependency with a **grouped import**: the C-header entries of a group are extracted as **one translation unit**, the stub `#include`s each entry in listed order, so an earlier entry satisfies a later one's prerequisites:

```c
import { "windows.h", "tlhelp32.h" } lib { "user32.lib", "gdi32.lib" };
```

Each header still registers only the decls that live in its own directory (the union of the group's header directories, plus the SDK `um/`<->`shared/` sibling expansion), so the group does not over-expose. Group-level `lib` and `define` clauses apply to the whole group; non-header (`.cb`/`.c`) entries in the same group route individually as usual. The grouped header set is folded into the cache key, so a header bound standalone never collides with the same header bound after a prerequisite.

#### Companion headers a library intentionally does not include

A separate, subtler case: a header that **compiles cleanly on its own** but deliberately leaves out a companion header, so a symbol you expected is simply absent from the bind (no error - the function just looks "undefined" at the call site). Auto-extern only sees decls reachable by `#include` from the header you bound; a companion that is never included is never parsed, so it is never externed - the in-scope directory filter never gets a chance to keep it.

The textbook example is SDL3: `SDL3/SDL.h` documents that it does **not** include `SDL3/SDL_main.h` ("SDL_main.h is special and not included here"), because that companion is meant to be pulled in only by the translation unit that owns `main`. So `import package-vcpkg "SDL3/SDL.h" from "sdl3";` binds the full API except the handful of entry-point helpers declared in `SDL_main.h` (e.g. `SDL_SetMainReady`). Calling one yields `Undefined ... SDL_SetMainReady` even though the rest of SDL linked fine.

Two ways to resolve it:

- **Bind the companion too.** For the plain header-binding forms, add it to a grouped import so both share one translation unit: `import { "SDL3/SDL.h", "SDL3/SDL_main.h" } lib "SDL3.lib";`. (The `import package-vcpkg` form takes a single header - it has no grouped variant - so this route applies to the manual `--c-include` / `import package` style, not the one-line vcpkg port import.)
- **Hand-declare the extern.** The missing symbol still lives in the import library, and hand-written `extern` declarations take precedence over auto-extern, so one line is enough regardless of import form:

```c
import package-vcpkg "SDL3/SDL.h" from "sdl3";
extern void SDL_SetMainReady();   // declared in SDL_main.h, which SDL.h does not include
```

### System headers (e.g. `windows.h`)

A bare `import "windows.h";` binds the system header with **no `--c-include` flag**: cflat auto-detects the latest installed Windows SDK include directory (`...\Windows Kits\10\Include\<ver>\um`, plus `shared`/`ucrt`/`winrt`) and uses it to resolve the header. The header's own directory then becomes the in-scope root, so its declarations are kept while the transitively-included CRT/MSVC headers are still filtered out. The parse itself relies on clang's in-process MSVC toolchain auto-detection, so the MSVC/UCRT/shared headers do not need to be named.

`kernel32.lib` is already on the default link line. Functions from other system libraries (e.g. `user32.lib` / `gdi32.lib` for a GUI app) are linked with the inline `lib` clause, naming the bare lib filename - cflat resolves it against the SDK lib dir it already discovered, so no `--c-lib` or absolute path is needed:

```c
import "windows.h" lib { "user32.lib", "gdi32.lib" };
```

See `example/windows/sysinfo.cb` (console, kernel32 only) and `example/windows/win_red_button.cb` (a GUI window + owner-drawn red button, linking user32/gdi32 via the inline `lib` clause).

Core's own Win32/CRT bindings live in the `os.windows` namespace, so they never collide with the header bind: `import "windows.h"` registers its structs under the MSDN names (`CONSOLE_SCREEN_BUFFER_INFO` with nested `dwSize.X`, `COORD`, ...) while core code reaches its own flattened copies as `os.windows._CONSOLE_SCREEN_BUFFER_INFO` etc. A namespaced `extern` keeps its bare linkage symbol, so `os.windows.Sleep` and the header's bare `Sleep` resolve to the same imported function.

A record the extractor cannot fully map - e.g. `INPUT_RECORD`, which embeds an *anonymous union* - registers as an opaque, unsized shell: usable through a pointer, but declaring one **by value** is a compile error ("incomplete layout"). Use core's flattened `os.windows._INPUT_RECORD` for by-value console input records (see `example/windows/console_raw.cb`).

The matching CLI flags supply the machine-specific paths (all repeatable):

```bash
cflat.exe app.cb --c-include <inc-dir> --c-lib <path/to/lib.lib> --c-define CURL_STATICLIB -o app.exe
```

| Flag | Description |
|------|-------------|
| `--c-include <dir>` | Header search root; also passed as `-I` to the AST dump |
| `--c-lib <path>` | Prebuilt import library (`.lib`) added to the `lld-link` line |
| `--c-define <NAME[=val]>` | Preprocessor `/D` applied to **every** clang-cl spawn (header dump, `.c` auto-extern dump, `.c` object compile) |

> `--c-define` is process-wide; an inline `define` clause applies only to its own import line and is appended after the CLI defines.

## Passing a CFlat function as a C callback

C APIs frequently take a function pointer (a `qsort` comparator, a Win32 `WNDPROC`, ...). A C function pointer is a **bare code address** - which is exactly what a CFlat thin `function<T>` is (an 8-byte `R(*)(Args)`). So a named function, a `function<>` value, or a *non-capturing* lambda passes straight across the C ABI. A **capturing** closure (`Lambda<T>`) has nowhere to carry its captured state in a bare C pointer, so it cannot - see [Function Pointers](LANGUAGE.md#function-pointers).

**Pass a named function or non-capturing lambda directly.** Declare the C parameter as `function<R(Args)>` and hand it a function name, a `function<>` value, or a non-capturing lambda - the compiler passes the bare code address:

```c
extern void qsort(void* base, u64 num, u64 size, function<int(void*, void*)> cmp);

int byInt(void* a, void* b) { int* pa = (int*)a; int* pb = (int*)b; return *pa - *pb; }

extern int main()
{
    int[5] xs = {5, 3, 1, 4, 2};
    qsort(&xs[0], 5u, 4u, byInt);                            // named function - OK
    qsort(&xs[0], 5u, 4u, (void* a, void* b) => {            // non-capturing lambda - OK
        int* pa = (int*)a; int* pb = (int*)b; return *pa - *pb;
    });
    function<int(void*, void*)> f = byInt;
    qsort(&xs[0], 5u, 4u, f);                                // function<> value - OK
    return xs[0];                                           // 1
}
```

**A capturing closure is rejected at compile time** when passed to a C function-pointer parameter:

```c
int base = 0;
qsort(&xs[0], 5u, 4u, (void* a, void* b) => {       // error: a capturing lambda cannot become
    return *(int*)a - *(int*)b + base;              //        a C function pointer 'function<T>'
});
```

A `Lambda<T>` value cannot implicitly become a C function pointer either; call `.toFunction()` (which returns the code pointer when the closure does not capture, or `nullptr` when it does) and null-check, or refactor the captured state into explicit parameters / globals / a `void* userdata` channel and pass a plain named function.

**Storing a callback in a C struct field** (e.g. `WNDCLASSEXA.lpfnWndProc`): the field is a bare `void*` (see above), so assign the function's address with a cast - `wc.lpfnWndProc = (void*)WndProc;`.

**`stdcall` callbacks.** A Win32 callback uses the `stdcall` (WINAPI) convention. Mark the CFlat function with the `stdcall` specifier so it matches on the 32-bit target (it is a no-op on x64, but keep it for portability):

```c
stdcall i64 WndProc(void* hwnd, u32 msg, u64 wParam, i64 lParam) { ... }
```

### Carrying context through a callback's `lParam` / `userdata`

A `stdcall` callback cannot capture, but almost every C callback API compensates with an
opaque integer- or pointer-width **context slot** it hands back verbatim: `EnumWindows`'s
`lParam`, `SetWindowLongPtr(GWLP_USERDATA)`, `EnumDisplayMonitors`, a timer or hook proc, the
`void* userdata` of most portable C libraries. The sanctioned CFlat idiom is to round-trip the
**address of a context struct** through that slot. This is the supported alternative to a
file-scope global, and unlike a global it is re-entrant: two concurrent enumerations each carry
their own context.

```c
import "hashset.cb";

struct EnumCtx { hashset<u32> seen = default; int calls = default; };

extern stdcall i32 onItem(void* handle, i64 lParam)
{
    EnumCtx* ctx = (EnumCtx*)lParam;         // borrow the caller's object back
    ctx.seen.add((u32)(i64)handle);
    ctx.calls = ctx.calls + 1;
    return 1;                                 // keep enumerating
}

extern int main()
{
    EnumCtx ctx;
    EnumWindows(onItem, (i64)&ctx);           // hand out the address, do NOT transfer ownership
    return ctx.calls;                         // ctx is still fully usable here
}
```

Three things make this legal and safe:

- **`(i64)&ctx` does not consume `ctx`.** Taking the address of a local is a borrow; the
  ownership analysis does not treat the cast as a move, so the local is still live - and still
  destroyed exactly once at scope exit - after the call. A context struct may therefore hold
  owning members (the `hashset<u32>` above) and they are freed normally.
- **The cast back inside the callback borrows.** `(EnumCtx*)lParam` yields a plain, non-owning
  `EnumCtx*`. It must not be `delete`d and must not be stored into a `unique` slot.
- **The lifetime contract is yours, not the compiler's.** The caller guarantees the context
  outlives the enumeration. That is the same contract a C or C++ caller works under; the
  compiler cannot prove it through an integer slot and does not try. Keep the context in a scope
  that plainly encloses the call - a local of the enclosing function, as above - and never hand
  out the address of a local that returns before the callback can fire (an async or
  timer/hook callback outliving its frame is the one shape to watch).

There is deliberately **no core helper** wrapping this. A generic `f<T>(alias T v) { return (i64)&v; }`
would look tidier but is unsound - it yields the address of the parameter binding, not of the
caller's object - so write the `(i64)&ctx` / `(T*)slot` pair directly, where it is visible.

## Binding via vcpkg (`import package-vcpkg`)

`import package-vcpkg "<header>" from "<port>";` lets cflat do the machine-specific bookkeeping itself: it walks up from the importing `.cb` for a `vcpkg.json`, runs `vcpkg install` once, and pushes the resolved include dir, import libs, and runtime DLLs into the same accumulators the manual flags use. No `--c-include` / `--c-lib`, no sibling `build.bat`.

```c
// test_libs/curl/curl_01_get.cb
import package-vcpkg "curl/curl.h" from "curl";

extern int main()
{
    void* curl = curl_easy_init();
    curl_easy_setopt(curl, CURLOPT_URL, "https://example.com");
    curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    return 0;
}
```

The nearest `vcpkg.json` (`test_libs/vcpkg.json` for the samples above) is the source of truth for what is allowed to be imported:

```json
{
  "name": "cflat-test-libs",
  "version-string": "0.0.1",
  "dependencies": [ "curl" ],
  "builtin-baseline": "d015e31e90838a4c9dfa3eed45979bc70d9357fc"
}
```

How it resolves:

- **Manifest discovery.** The compiler walks up from the source file's directory until it finds a `vcpkg.json`. The walk stops at a `.git` directory so it cannot escape the project root. If none is found, the compiler errors with a `vcpkg new --application` hint.
- **Port validation.** Every `from "<port>"` must appear in the manifest's `dependencies`. A missing port produces a copy-pasteable `vcpkg add port <name>` command and aborts the build - the manifest stays authored by the user, not synthesized by the compiler.
- **vcpkg.exe discovery.** Order: `--vcpkg-exe`, `VCPKG_ROOT`, the VS-bundled `<VS>\VC\vcpkg\vcpkg.exe` (located via `vswhere`), then `vcpkg.exe` on `PATH`.
- **Install + resolution.** `vcpkg install --triplet <triplet>` runs in the manifest directory; the include dir, every `.lib` under `vcpkg_installed/<triplet>/lib`, and every `.dll` under `<triplet>/bin` belonging to the port closure are wired into clang-cl and `lld-link`. The DLLs are copied next to the produced `.exe` from the authoritative vcpkg list (deduped against the legacy `--c-lib` sibling-DLL probe). The install is watermark-gated (re-runs only when `vcpkg.json` is newer than `vcpkg_installed/vcpkg/status`), so incremental builds don't re-spawn vcpkg.
- **Skipping the install.** `--vcpkg-no-install` suppresses the `vcpkg install` spawn for a CLI build: cflat consumes an already-populated `vcpkg_installed/<triplet>/` tree and **errors out** if the port isn't present (useful for offline / locked-down or CI builds where packages are pre-provisioned). This is the same skip the LSP always applies, but in CLI mode a missing package is a hard error rather than a silent skip.
- **LSP mode.** The `vcpkg install` subprocess is gated off when the compiler is running as the language server, so keystroke-driven analyses never spawn vcpkg. A package that isn't installed yet is skipped silently (no error diagnostic) - the symbols simply stay unindexed until a CLI build populates the tree.

Like `import package`, a vcpkg import accepts inline `define` clauses scoped to that header's clang bind (same effect as `--c-define`, layered on top of it):

```c
import package-vcpkg "SDL3/SDL.h" from "sdl3" define "SDL_MAIN_HANDLED";
import package-vcpkg "x.h" from "port" define "FOO" define "BAR=2";   // repeatable
```

The triplet defaults from `--platform` (`x64` -> `x64-windows`, `x86` -> `x86-windows`) and can be overridden:

| Flag | Description |
|------|-------------|
| `--vcpkg-exe <path>` | Explicit `vcpkg.exe`; bypasses VS-bundled / `VCPKG_ROOT` / `PATH` discovery |
| `--vcpkg-manifest <path>` | Explicit `vcpkg.json`; skips the upward walk |
| `--vcpkg-triplet <triplet>` | Override the platform-derived default (e.g. `x64-windows-static`) |
| `--vcpkg-no-install` | Do not run `vcpkg install`; consume the existing `vcpkg_installed/` tree and error out if a port is missing |

> `import package-vcpkg` and `import package` push into the same internal accumulators - you can mix a vcpkg-resolved port with a hand-pathed `--c-lib` in the same build. Defines from a vcpkg port's documented usage are applied automatically; add extra ones with an inline `define` clause or `--c-define`.
