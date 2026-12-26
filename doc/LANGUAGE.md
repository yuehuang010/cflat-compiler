# Language & Core Library Features

## Table of Contents

- [Types](#types)
  - [Primitives](#primitives)
  - [Explicit-Width Integers](#explicit-width-integers)
  - [`string`](#string)
    - [String interpolation](#string-interpolation)
  - [Structs](#structs)
  - [Enums](#enums)
  - [`= default` Initialization](#-default-initialization)
  - [Brace Initializers](#brace-initializers)
- [Const](#const)
- [Functions & Core Collections](#functions--core-collections)
  - [Overloading](#overloading)
  - [Default Parameters](#default-parameters)
  - [Named Parameters](#named-parameters)
  - [Returning Multiple Results](#returning-multiple-results)
  - [Forward References](#forward-references)
  - [Inline Return-Block Functions](#inline-return-block-functions-experimental)
  - [Function Pointers](#function-pointers)
  - [Lambdas](#lambdas)
- [Generics/Templates & Ownership](#genericstemplates--ownership)
  - [Generic Structs](#generic-structs)
  - [Generic Functions](#generic-functions)
  - [Generic Type Constraints](#generic-type-constraints)
  - [`is_pointer(T)` Intrinsic](#is_pointert-intrinsic)
- [Tuples](#tuples-coretuplecb)
  - [Tuple Type Syntax](#tuple-type-syntax)
  - [Tuple Construction](#tuple-construction)
  - [Destructuring Declaration](#destructuring-declaration)
  - [`ITuple<T...>` Interface](#ituplet-interface)
- [Interfaces & Polymorphism](#interfaces--polymorphism-coreinterfacescb)
  - [Defining and Implementing Interfaces](#defining-and-implementing-interfaces)
  - [Interface Parameters (VTable Dispatch)](#interface-parameters-vtable-dispatch)
  - [Generic Interfaces](#generic-interfaces)
  - [Interface Inheritance](#interface-inheritance)
  - [`is` and `as` Operators](#is-and-as-operators)
  - [Switch on Interface Type](#switch-on-interface-type)
- [Ownership / Lifetime (`move`)](#ownership--lifetime-move-keyword)
  - [Assignment (`dest = src`)](#assignment-dest--src)
  - [`move` Return Type](#move-return-type)
  - [`alias` Return Type (borrow)](#alias-return-type-borrow)
  - [`alias` Parameter (borrow of the caller's object)](#alias-parameter-borrow-of-the-callers-object)
  - [`bond` Lifetime Keyword](#bond-lifetime-keyword)
  - [File-Scope Global Initializers](#file-scope-global-initializers)
  - [Ownership at Global and `static` Scope](#ownership-at-global-and-static-scope)
- [Namespaces & Modules](#namespaces--modules)
  - [Namespaces](#namespaces)
  - [`using` Aliases](#using-aliases)
  - [Module Imports](#module-imports)
- [Type Casting](#type-casting)
- [Null-Safety](#null-safety)
  - [Null-Conditional Access (`?.`)](#null-conditional-access-)
  - [Null-Coalescing (`??`)](#null-coalescing-)
- [Type Introspection](#type-introspection)
  - [`typeof`](#typeof)
  - [`nameof`](#nameof)
  - [`sizeof` / `alignof`](#sizeof--alignof)
- [Annotations](#annotations)
- [Reflection](#reflection)
  - [`IReflector` Interface](#ireflector-interface)
  - [`reflect(value, visitor)`](#reflectvalue-visitor)
  - [Compile-Time Serialization (`json_const` and `xml_const`)](#compile-time-serialization-json_const-and-xml_const)
- [Range-Based For](#range-based-for)
- [Control Flow](#control-flow)
  - [Ternary Operator (`? :`)](#ternary-operator--)
  - [`break` and `continue`](#break-and-continue)
  - [Pointer Arithmetic](#pointer-arithmetic)
- [Other Features](#other-features)
  - [Operator Overloading](#operator-overloading)
  - [Bitwise and Shift Operators](#bitwise-and-shift-operators)
  - [Numeric Literals](#numeric-literals)
  - [Built-in Identifiers](#built-in-identifiers)
  - [Reserved Keywords and Intrinsics](#reserved-keywords-and-intrinsics)
  - [Compile-Time Conditionals (`if const`)](#compile-time-conditionals-if-const)
- [`program` Keyword](#program-keyword)
- [C Interop](#c-interop) ([full reference](C_INTEROP.md))
- [WinMD / COM](#winmd--com) ([full reference](WINMD.md))
- [Windows Application Manifest](#windows-application-manifest-manifest-declaration) (`manifest`)
- [Application Metadata](#application-metadata-application-declaration) (`application`)
- [JSON](#json-libjsoncb)
- [Debug Info](#debug-info)
- [Compiler CLI](#compiler-cli) ([full reference](CLI.md))
- [Standard Library](#standard-library)
- [Threading & Memory Management](THREADING.md)
- [HPC & SIMD (`vectorize`, `simd<T,N>`)](HPC.md)

---

## Types

### Primitives

The CFlat primitive set includes `int`, `char`, `short`, `long`, `float`, `double`, `bool`, and
`void`, plus fixed-width and C++ character primitives described below.

**C spellings are aliases.** C's multi-word spellings are accepted and mean exactly the CFlat
type in the table - the same type, not a look-alike, so `f(long long)` and `f(i64)` declare the
same function. The trailing `int` is optional where C allows it (`unsigned long int`,
`long long int`).

| C spelling | CFlat |
|------------|-------|
| `signed char` | `i8` |
| `unsigned char` | `u8` |
| `short int`, `signed short`, `signed short int` | `short` |
| `unsigned short`, `unsigned short int` | `u16` |
| `signed`, `signed int` | `int` |
| `unsigned`, `unsigned int` | `u32` (or `uint`) |
| `long int`, `signed long`, `signed long int` | `long` |
| `unsigned long`, `unsigned long int` | `ulong` |
| `long long`, `long long int`, `signed long long`, `signed long long int` | `i64` (or `longlong`) |
| `unsigned long long`, `unsigned long long int` | `u64` (or `ulonglong`) |
| `long double` | `longdouble` |

The C++ character spellings `char8_t`, `char16_t`, `char32_t`, and `wchar_t` are accepted as
aliases for `c8`, `c16`, `c32`, and `wchar`. These are identity types for C++ template
specializations, not aliases for `i8`, `u16`, `u32`, or one another. `c8`, `c16`, and `c32` are
unsigned 8-, 16-, and 32-bit values. `wchar` follows the target ABI: it is unsigned 16-bit on
Windows and signed 32-bit on the supported LP64 targets.

`long double` and `longdouble` name the same native CFlat type. It uses the `double` LLVM
representation and preserves its C++ identity on targets where `long double` is 64-bit IEEE.
C++ `long double` interop remains refused on targets with a different representation.

`int` and `long` follow the native C ABI of the **target** platform, exactly as a C compiler
would - the target is the one selected by `--platform`, not the host you compile on. `long` is
32-bit on Windows (LLP64) and on 32-bit targets, 64-bit on macOS/Linux (LP64); `ulong` is its
unsigned counterpart. `int` is 32-bit on every target CFlat supports, since all of them are
LLP64, LP64 or ILP32. `i64`/`u64` are always 64-bit regardless of target.
Use `i64`/`u64` when a fixed 64-bit width is wanted regardless of target, `i128`/`u128` for a
fixed 128-bit width (C's `__int128` / `unsigned __int128` bind to them); use `long`/`ulong`
only to match a C or C++ API that is declared with C's `long` (for example `strtol`, `labs`,
`std::vector<unsigned long>`).

### Explicit-Width Integers

CFlat provides fixed-width integer types as first-class names:

| Signed | Unsigned | Width  |
|--------|----------|--------|
| `i8`   | `u8`     | 8-bit  |
| `i16`  | `u16`    | 16-bit |
| `i32`  | `u32`    | 32-bit |
| `i64`  | `u64`    | 64-bit |
| `i128` | `u128`   | 128-bit |

```c
i8  s8    = 100;
u32 flags = 0xFFFFFFFF;
i64 bigNum = 200000;
```

`i32` and `int` are the same type and are freely interchangeable.

**128-bit integers.** `i128` and `u128` are ordinary fixed-width integers scaled to 128
bits: the same arithmetic, comparison, bitwise, shift, and compound-assignment operators as
`i64`/`u64`, the same implicit widening from every narrower integer, and the same rule that
narrowing at a call argument needs an explicit cast. Initialization, assignment, and return
narrow implicitly, keeping the low bits. Casts between `i128` and `u128`, to and from `float`
and `double`, and to and from pointers follow the `i64` rules. `sizeof(i128)` is 16. They are
legal generic type arguments (`list<i128>`).

```c
i128 wide  = 170141183460469231731687303715884105727;   // literal above 64 bits
u128 umax  = 340282366920938463463374607431768211455;
i128 n     = (i128)18446744073709551616 + 5;             // (2^64 + 5)
u128 wrap  = umax + (u128)1;                             // 0: wraps like every fixed width
i128 sh    = (i128)1 << 64;                              // shifts by 64 and more are meaningful
string s   = wide.toString();                            // decimal, via CFlat division by 10
i128 back  = s.parseI128();                              // parseU128 for u128
i64  low   = (i64)n;                                     // explicit narrowing only
```

Formatting never goes through C varargs: a 128-bit value has no portable `printf`
conversion, so `toString()` and the `string` conversion operator do the decimal
conversion in CFlat. Pass an `i128` to a variadic C function only after converting it
yourself.

**Mixed-signedness arithmetic follows C's usual arithmetic conversions.** An
`i8`/`i16`/`u8`/`u16` operand is promoted to a signed `i32` before the operation, and the result
IS that `int`, exactly as C computes it: `(i8)-1 < (u8)3` is true, `(i8)-1 / (u8)3` is `0`,
`(u8)200 + (u8)100` is `300`, `(u8)200 * 1000` is `200000`, and `(u8)200 << 2` is `800`.
Storing the result into a sub-int variable truncates at the store (`u8 r = a + b;` with
`a = 200`, `b = 100` leaves `r` at `44`). Signedness - `/`, `%`, the comparisons and `>>` -
follows C.
At 32 bits and wider the C rule applies unchanged: the unsigned operand wins when its width
covers the other's, so `(i32)-1 < (u32)3` is false.

Unary `-` and `~` on a sub-int operand, and a `?:` whose two arms are sub-int with DIFFERENT
signedness, are C-exact as well: the result is a signed `int`. So `-(u8)128` is
`-128`, `~(u8)128` is `-129`, and `cond ? (u8)255 : (i8)-1` is `-1` when `cond` is false. Storing the result back
into a narrow variable truncates as C does (`u8 x = -(u8)128;` leaves `x` at `128`), and so does
returning it from a function whose declared return type is narrower (`u8 f(u8 x) { return -x; }`
returns `128` for `x == 128`).

### `string`

`string` is a built-in value type with layout `{ i8* _ptr, i32 _len }`. String literals are automatically wrapped into a `string` when assigned to a `string` variable or passed to a `string` parameter.

String literal encoding prefixes follow C conventions: `u8"..."` is a narrow UTF-8 byte
string, `u"..."` is a NUL-terminated `c16` UTF-16 sequence, and `U"..."` is a
NUL-terminated `c32` UTF-32 sequence. `L"..."` is a NUL-terminated `wchar` sequence;
`wchar` is 16-bit on Windows and 32-bit elsewhere. Non-BMP characters use UTF-16 surrogate
pairs in 16-bit sequences. Prefixed literals decay to pointers to their element type, so they
can be passed to matching C and C++ character-pointer parameters. Adjacent literals are not
concatenated, prefixed or not; join them with `+`. Interpolation is supported only in unprefixed
and `u8` string literals.

```c
string s = "hello";
s.length();   // 5
s.data();     // (const char)* - read-only, null-terminated bytes
s.data_mut(); // char* - writable; a borrowed string (literal, char* wrap) is copied into an owned buffer first
```

Concatenation with `operator+` - produces a freshly allocated buffer:

```c
string a = "hello";
string b = a + " world";          // string + (const char)*
string c = a + b;                 // string + string
```

Any type implementing the `IString` interface participates in concatenation via its `ToString()` method:

```c
class Greeting : IString
{
    string ToString() { return "world"; }
};

Greeting g;
string result = "hello " + g;     // "hello world"
```

For incremental building, use `stringbuilder` - a mutable, growable buffer with `append`, `appendCStr`, `appendChar`, `clear`, and `toString`. `append` takes strings, characters (`sb.append('!')`), numbers and `bool`; an `i8` is a number.

The standard library provides a broad set of string operations. A few examples to show the flavor:

```c
// Searching and testing
s.indexOf("lo");          // 3, or -1 if absent
s.startsWith("hel");      // true
s.contains("ell");        // true
bool ordered = s < t;     // lexicographic order

// Allocating transforms - result is owned, freed at scope exit
string upper = s.toUpper();
string trimmed = s.trim();
string part = s.substring(1, 3);
string fixed = s.replace("ell", "ELL");

// Split and join
list<string> parts = "a,b,c".split(",");
list<string> words = "a,,b,".split(",", true); // ["a", "b"] - drops empty fields
string joined = join("-", parts);         // "a-b-c"
```

Use LSP hover or `cflat.exe --symbol <name>` to browse the full API surface.

> **`charAt` clamps, does not signal EOF.** `s.charAt(i)` clamps `i` to
> `[0, length-1]` and returns the last character when `i >= length`. It cannot
> serve as an EOF sentinel. Always guard with an explicit bounds check:
>
> ```c
> // WRONG - charAt(len) returns last char, not 0
> while (s.charAt(pos) != '\n') pos++;
>
> // Correct
> while (pos < s.length() && s.charAt(pos) != '\n') pos++;
> ```
>
> For an empty string, `charAt` returns `0` regardless of the index.

Stringify a primitive explicitly with `value.toString()` (and `value.toString(base)` for an integer radix). A bare `(string)value` cast on a primitive is rejected - this keeps the owning heap allocation visible and matches C#/Java/Rust/Go:

```c
i64 n = 42;
string s = n.toString();        // "42"
string hex = n.toString(16);    // "2a"
double d = 3.14;
string sd = d.toString();       // "3.14"
```

For your own types, implement `IString` (`string ToString()`); string interpolation and concatenation pick it up automatically.

#### `char*` and `string`: the c-string boundary

`char*` (a raw C string) and `string` are distinct types that meet under a deliberate set of rules.

**Coercion is one-way.** `char*` -> `string` is implicit everywhere - call arguments, `==`, `+`, declaration initializers - by wrapping the pointer in a non-owning `string` (the `_len` comes from `strlen`). `string` -> `char*` is *never* implicit; call `.data()` to hand a `string` to a C API. The asymmetry is intentional: an implicit outbound decay would silently hand off a borrow whose lifetime matters, exactly where it matters most (extern C calls).

```c
extern void takesCStr(const char* s);   // a C function
string s = "hello";
takesCStr(s.data());                    // explicit - the borrow is visible
```

**`data()` is read-only; `data_mut()` writes.** `data()` returns `(const char)*`: a borrowed `string` may wrap a literal in read-only memory, so a write through it, or passing it to a `char*` parameter, is refused. `data_mut()` returns `char*`. On a borrowed string it first copies the bytes (length + NUL) into an owned buffer the string then owns (copy-on-write, like Rust `Cow::to_mut`); on an owned string it returns the existing buffer, so writes land in place. The literal itself is never touched: after `string s = "x"; s.data_mut()[0] = 'y';`, a later `"x"` still reads `"x"`. On a by-value `string` parameter, `data_mut()` uses a private copy; the callee frees that buffer at scope exit, or transfers it when the parameter is returned or moved. The caller's string remains unchanged.

**Wrapping a `char*` borrows; it does not copy.** `(string)charPtr` (and the implicit coercion) produce a non-owning `string` that aliases the original buffer - it is *not* freed when that `string` goes out of scope, and it must not outlive the buffer it points at. To take ownership of an independent copy, call `.copy()`:

```c
string borrowed = (string)cptr;       // aliases cptr's bytes; do not outlive cptr
string owned     = ((string)cptr).copy();  // independent heap copy, freed at scope exit
```

Moving a borrowed `string` into a container is safe: `list<string>::add` / `dictionary::set` take `move string` and heap-copy a non-owning argument at the call site, so the container owns its own copy and freeing it never touches the borrowed buffer.

**`char* == char*` compares pointers, not content.** A `char*` is a raw C pointer, so `==` is pointer identity (`p == nullptr` and identity checks work as in C). Note that the compiler interns identical string literals to a single pointer, so two `"hello"` literals can *look* like a content compare while two heap buffers with the same bytes do not. To compare content, wrap one side so the `string` overload (`memcmp` over `_len`) runs, or use `strcmp`:

```c
bool sameContent = (string)a == b;    // value-compares the bytes
```

`string == string` is byte-exact over the tracked length, so it correctly handles embedded NUL bytes (unlike `strcmp`).

**`char* + char*` concatenates.** Pointer + pointer has no meaning in C, so `+` on two c-strings allocates a fresh owned buffer and concatenates (the caller frees it). `ptr + int` remains pointer arithmetic.

```c
(const char)* a = "foo";
(const char)* b = "bar";
string r = a + b;        // "foobar" - owned, freed at scope exit
```

**The cast rule, unified.** `(string)charPtr` is legal because it is a non-allocating borrow (no hidden cost). `(string)primitive` is rejected because it would hide a heap allocation - use `value.toString()` so the allocation is visible. The two rules are one principle: a `string` cast is allowed exactly when it does not allocate.

#### String interpolation

Any string literal containing `{expr}` is automatically treated as an interpolated string - no prefix required. Each `{expr}` segment is converted to `string` (primitives via their built-in stringification, custom types via `IString`) and the segments are concatenated at runtime:

Use a Rust-style raw prefix to keep a literal's contents verbatim, without interpolation or escape processing. `r"..."` ends at the next quote; add matching hashes on both sides when the content needs quotes, as in `r#"say "hi""#`. Raw literals can span lines, and the `r` must touch the opening quote. A raw literal can be adjacent to an ordinary interpolated literal; each token keeps its own rules:

```c
const char* json = r#"{"name":"Ada"}"#;
string line = r"a{" "b{n}";             // `a{b<value>` (only the second token interpolates)
```

For example, `r"\n"` contains a backslash followed by `n`. Ordinary adjacent literals without a raw token remain an error; use `+` to join those.

```c
string name = "World";
string greeting = "Hello {name}!";   // "Hello World!"

int n = 42;
string msg = "n={n}";               // "n=42"

string a = "foo";
string b = "bar";
string both = "{a} and {b}";        // "foo and bar"
```

Any `IString` implementor works inside `{}`:

```c
class Point : IString
{
    int x = 0; int y = 0;
    string ToString() { return "{x}, {y}"; }   // nested interpolation
};

Point p; p.x = 10; p.y = 20;
string s = "Point is {p}.";   // "Point is 10, 20."
```

**Brace escaping** - use `{{` or `\{` for a literal `{`, and `}}` or `\}` for a literal `}`:

```c
string s = "value is {{x}} = {x}";   // "value is {x} = 42"  (x == 42)
```

An empty brace pair `{}` holds no expression, so it is ordinary text and does not make the
literal interpolated - `"a = {} b"` stays a plain `char*` reading `a = {} b`. The same is true
of a `{` with no matching `}`. Once the literal is not interpolated, `}}` still folds to `}` as
usual, so `"a {}} b"` reads `a {} b`.

> **Any other `{` in a string literal triggers interpolation.** This is a common surprise
> when embedding JSON, format strings, or code templates. When a `{` is encountered but the
> content inside is not a single valid expression, the compiler reports a located error at the
> brace ("'{' in this string starts an interpolation, but the text between the braces is not a
> single valid expression"), suggesting `{{` / `}}` for literal braces.
>
> Escape all literal braces that are not meant as interpolation anchors:
>
> ```c
> // BROKEN - compiler sees {value} as an interpolation and {"key"...} as a bad expression
> string tpl = "{"key": "{value}"}";
>
> // Correct - all structural braces escaped
> string tpl = "{{\"key\": \"{value}\"}}";   // {"key": "<content of variable 'value'>"}
> ```

### Structs

Structs support field defaults, member functions, constructors, and destructors:

```c
struct MyStruct
{
    int num1 = 1;
    int num2 = 2;

    int Total()
    {
        return num1 + num2;
    }

    ~MyStruct()
    {
        // runs when instance goes out of scope
    }
};

MyStruct s = MyStruct();
s.num1 = 10;
int t = s.Total();   // 12
```

Struct members are destroyed in reverse declaration order (as in C++), after the user destructor body if
there is one; elements of a fixed-array member are destroyed in reverse index order.

Every constructor runs the field-initialization phase first. `MyStruct()` then runs the user
no-argument body, while `MyStruct(args)` runs only its own body; it does not delegate to the
user no-argument constructor. Use a direct `MyStruct()` call when that body is wanted.

A constructor can initialize fields directly, with a member initializer list as in C++:

```c
struct Range
{
    int low = 0;
    int high = 10;
    int width = high - low;

    Range(int a) : low(a), high(a + 5) { }
};

Range r = Range(3);   // low 3, high 8, width 5
```

A listed field is built from its arguments and its default does not run; the others run their defaults. Fields are
initialized in declaration order, whatever the order of the list. This is also how a field of a C++ class that
cannot be assigned gets its constructor argument. An entry with several arguments, `f(a, b)`, builds the field with
its constructor, exactly as `f(T(a, b))` would: the arguments follow the rules of a call, and the field is constructed
and destroyed once. A const field takes its entry too, as its one write. Not supported yet: an array field from a
value, a union member, a named or braced argument, and calling another constructor of the same struct.

```c
struct Pair { int a = 0; int b = 0; Pair(int x, int y) { a = x; b = y; } };

struct Holder
{
    const Pair p = default;   // a const field: the list is its one write
    int tag = 0;

    Holder(int x) : p(x, x + 1), tag(2) { }
};

Holder h = Holder(3);   // h.p.a 3, h.p.b 4, h.tag 2
```

Every struct is default-constructible from its field initializers. A declared constructor with
arguments is an additional initializer and never removes default construction (unlike C++), so
`T x;`, `T x = { f = 1 };` and an array `T[3] a;` compile and skip every constructor body.

Fields are initialized once each, in declaration order, as in C++ aggregate initialization: a field given in a
brace list takes that value and its default does not run; an omitted field runs its default, which sees the
earlier fields already initialized. Each default is a full expression (`int id = next++;` increments once).
A given member whose struct has a written constructor, or a field whose default is `new T()`, may still be
constructed first and then replaced.

A `static` data member is one storage shared by every instance, as in C++: `Spec.value`, `a.value` and a bare
`value` inside the struct name the same object, and it takes no slot in `sizeof` or alignment. A bare name means
the member before any namespace, global, type or function of the same name. It is shared when a file-scope
global of the same type and initializer is accepted (the exceptions are listed below). A compile-time constant is
built before `main`; any other initializer (a call, another static, a global) is a run-time one that runs once before
`main`, in declaration order with the file's globals. An owning type (`string`, `unique`, `list<T>`, a struct with a destructor) shares its storage
under the globals ruling: its run-time initializer runs once before `main`, and what a global refuses (an implicit
consume of a borrowed owner, a view) the static refuses with the same message; nothing is destroyed at exit. The forms that fold to a constant are:

- a scalar: none (zero), `default`, or a constant expression over literals, enumerators, `sizeof` / `alignof` /
  `offsetof` / `countof`, const globals and earlier const statics;
- a pointer: none, `default`, `nullptr`, a string literal, the address or array name of a global, or a cast of one;
- a fixed array of those, written type-first (`static int[3] values;`): none, `default` or a brace list; a `char` or
  `u8` array also a string literal (`static char[6] tag = "abc";`);
- `simd` and interface types: none or `default`;
- a CFlat struct, class or union, of this file or an imported one (core types too), with no written constructor:
  none, `default`, `{}` or a field list `{ a = 5 }`, when every field default and listed value is a constant;
- an interface type: also the address or name of a file-scope object; a view (`int[]`): also a file-scope array.

A non-owning struct with no written constructor also takes a run-time value (`static P p = makeP();`). `new T` and `new T[n]`
are run-time pointer values.

A generic struct or class has one storage per instantiation: `Box<int>.n` and `Box<long>.n` are distinct, and every
object of one instantiation, in every file that uses it, shares it; its initializer runs once per instantiation. Its
type and value parameters are substituted before the test, so `static T last = default;` is an `int` in `Box<int>`,
and `static int n = K * 2;` is a constant for each `K`.

Refused for now: a field initializer list on an owning struct's `static` member, and a `static` member inside a `lock`
clause. Both refusals, and the C-style size form `static int a[3];` (write `static int[3] a;`), hold in a nested struct
too. A plain generic struct's field list is shared per instantiation, as its file-scope global is.

A type with a written constructor is shared where the global can build the value: `Cc(4)`, `mc()` or another `Cc`; a
value a one-parameter constructor takes as it is (a variable of exactly that type, a non-zero literal of its kind, and
`+ - *` of these); and no initializer when default construction runs no constructor. `T` must be non-owning here.
A literal the parameter cannot hold exactly (`1.1` for a `float`, 300 for a `u8`) is refused, as for a global.

The other `static` members keep their per-instance meaning (each object has its own copy, counted in `sizeof`):

- a member of a `[cpp]` or winrt type, a function pointer, `Lambda<>` or `function<>` value (`= default` too), a type
  named through a `using` alias, and a `const` without an initializer;
- a type with a written constructor (its own, a base's or a contained field's; generic or imported too) when default
  construction runs one, or the value is not one listed above (a literal through `Cc(const char*)`, `nullptr`, a pointer, a
  method call, an array element, a cast or widened value, a value of a type spelled differently inside its namespace);
- a scalar whose value starts with a parenthesized const or array name (`(K) * 2`, `(arr) + 1`);
- a non-owning type whose default construction is not a constant: a field default that is a call, reads a sibling
  field, a non-const global or a `const` pointer or float by name, or uses `&&` / `||`; a fixed array of them, or of
  a type that implements an interface, without a constant brace list; and a type that implements an interface and
  holds a struct array field (an owning one only with `default` or `{}`, as `BucketAllocator`);
- a struct with a C record field, a `function<>` field with an initializer or a scalar-built `simd` field, a C struct from
  a call, a `(long)&x` value, and a field list with a run-time value (`{ a = mk() }`);
- a type that owns only through an `if const` arm and whose defaults the compiler cannot prove constant;
- a fixed array of non-owning elements that are not all constants (calls, enumerator names, field lists);
- a `simd` built from anything but `default`, a pointer from a literal (`= 0`), and an interface or view that does
  not name a file-scope object or array (`static I i = somePointer;`);
- an initializer that names an instance field, instance method or `this` of its owner (fields inside `if const` and
  `lock` groups included);
- a `static` that implements an interface field or is named like a type nested in the same struct;
- a `static` of a struct nested in a `[cpp]` or winrt struct.

A struct nested in a struct (any depth, also in a generic or namespaced owner) has the same storage rule: one
`static` per owner path, shared by every object and file, and not counted in `sizeof` of the nested struct or its
outer struct. `Outer.Inner.n`, `ns.Outer.Inner.n` and a `using` alias of `Outer.Inner` name it, also from inside
`Inner` (`Outer.n` names an outer static there). A bare `n` in `Inner`'s own methods, lambdas and initializers finds
the innermost struct's static first, then each enclosing struct's outward, before any namespace or file-scope name.
The walk stops at the first struct that has any member of that name: an inner method, field or nested type hides
an outer static of the same name (C++ rule). A field default in `Inner` (`int k = n + 1;`) reads the same names,
evaluated at each construction. A local or parameter still wins, and an outer instance field or method is still
not reachable. So a bare name that
is both an outer static and a file-scope global now means the outer static inside a nested struct (C++ rule; before,
it read the global). Statics of a nest are initialized in source order across the nest, as C++ does for inline
statics. A generic outer has one storage per instantiation: `Box<int>.Inner.n` and `Box<long>.Inner.n` are distinct.

One comma declaration (`static int a = 1, b = x;`) is decided as a whole: if one name stays per instance, all do.
A type name in a cast or `sizeof`, a name read after `.` or `->`, a named argument's label, and a lambda's parameters
and locals are not references to the owner.

### Unions

Unions use C++-style raw storage: they have no hidden active-member tag and their size is
exactly the storage needed for the largest arm. The compiler never synthesizes destruction for
union members, because it cannot know which arm is active. An explicitly written union destructor
still runs, but it owns its cleanup policy.

Use an enclosing struct when alternatives need lifetime management. Keep the tag outside the
union and release the selected raw resource in the wrapper destructor:

```c
enum ValueKind : int { Number, Node };
union ValueData { int number; Node* node; };

struct Value
{
    ValueKind kind = ValueKind.Number;
    ValueData data = default;

    ~Value()
    {
        if (kind == ValueKind.Node && data.node != nullptr)
        {
            Node* p = move data.node;
            delete p;
        }
    }
};
```

#### Member access: `.` and `->`

Use `.` on a value and `->` on a pointer. Both reach **fields and methods** - `->`
dispatches a method through a pointer exactly as `.` does on a value:

```c
MyStruct  s = MyStruct();
MyStruct* p = &s;

int a = s.Total();    // value: dot
int b = p->Total();   // pointer: arrow - same method, dispatched through p
p->num1 = 10;         // field through a pointer
```

`->` is kept as a deliberate convenience for porting C code; it is not required (CFlat could
infer member access from the operand type), but it lets C/C++ source move over unchanged. It
is the natural spelling once a kernel passes large aggregates by pointer - e.g. a
`CsrMatrix* a` argument calling `a->spmv(x, y, n)`.


### Enums

Enums have an explicit backing type and their members are accessed with dot notation:

```c
enum Color : u8 { Red = 1, Green, Blue = 5 };
u8 c = Color.Red;    // 1
u8 b = Color.Blue;   // 5
```

### `= default` Initialization

The `default` keyword initializes primitives to zero and structs to their declared field defaults:

```c
int      n = default;   // 0
bool     b = default;   // false
MyStruct s = default;   // fields get their declared initial values
```

A struct field that has **no declared initializer** is zero-filled (0 / `false` / `nullptr`), so `= default` always produces a fully-initialized value - no field is left holding stack garbage:

```c
struct Mixed { int a = 7; int b; int c = 9; int d; };

Mixed m = default;      // a = 7, b = 0, c = 9, d = 0
Mixed z = {};           // same - `= {}` is the empty-brace spelling of value-init
```

The recommended style is still to give every field its own `= default` at the declaration (the standard library does this throughout), but a field that slips through is zeroed rather than left undefined.

`default` is also a **value**, not only an initializer: it may appear on the right of an assignment, where it takes the type of the destination. Re-defaulting in place destructs the old contents first, so an owning field is freed rather than leaked:

```c
Mixed m = default;
m.a = 42;
m = default;            // back to a = 7, b = 0, c = 9, d = 0
```

A position with no known destination type (an untyped `auto`, for instance) has nothing to default to, and is reported as an error.

---

### Brace Initializers

A brace list `{ ... }` initializes structs, fixed-size arrays, length-inferred array-views, and
the generic containers `list<T>` / `array<T>` / `dictionary<K,V>`. The element form depends on the
target type.

**Structs - named fields** (`field = value`, any order; omitted fields keep their declared defaults):

```c
struct Point { int x = default; int y = default; };

Point p = {x = 1, y = 2};
Point q = {y = 5};          // x stays at its default (0)
```

A *positional* list on a struct (`Point p = {1, 2}`) is a compile error - use named fields.
Nested named braces work in ordinary struct declarations and initializers too: `Outer o = { inner = { x = 1 } };`.
A brace argument to an overloaded callee takes the struct of the overloads that can take the call (arity, receiver, named fields); `f(T)` with `f(move T)` takes the `move` one. Several structs left: refused, naming them.

**Fixed-size arrays `T[N]` - positional** (the size belongs to the type). Fewer elements than `N`
leaves the trailing slots unset: scalar slots are zero-filled, struct slots are constructed like an
omitted element (field defaults, or the CFlat constructor); more than `N` is an error:

```c
int[5] a = {7, 8, 9};       // -> {7, 8, 9, 0, 0}
int[3] b = {100, 200, 300};
char[4] c = {72, 73, 0, 0}; // 'H', 'I'
```

**Length-inferred array-view `T[]` - positional.** `T[]` is a thin `T*`; the brace list both
supplies the backing storage and infers its length. An empty `{}` is an error (nothing to infer
from); use an explicit `T[N]` for a zero-length-but-sized array. Note: `T[]*` and `T[N]*`
(pointer-to-array-view / pointer-to-fixed-array) are not valid types - to return several
results, return one `array<T>` and pass extra arrays as `T[]` out-parameters and scalars as `T*`
(see [Returning Multiple Results](#returning-multiple-results) for the pattern and the noalias
guarantee). A fresh `new T[n]` cannot be returned as a bare `T[]` or `T*`: the element count
would be lost at the boundary. Return `array<T>`, or `move T[]`, which carries the count with
the view (`move T*` does the same on a pointer). The caller binds the result to a `T[]` view
(`double[] v = makeBuffer(n);`); the view keeps the count for its scope-exit cleanup.

```c
int[]    v = {11, 22, 33};  // backing [3 x int]; v points at element 0
string[] s = {"x", "y"};    // char* literals coerced to string
```

**Containers - positional for `list`/`array`, `key: value` for `dictionary`:**

```c
import "list.cb";
import "dictionary.cb";

list<int>            li = {10, 20, 30};          // -> add() per element
list<string>         ls = {"a", "b", "c"};       // char* literals coerced to string
array<int>           ai = {1, 2, 3, 4};          // -> init(4) then set(i, v)
dictionary<int,int>  di = {1: 100, 2: 200};      // -> set(k, v) per pair
dictionary<string,string> ds = {"k": "v"};
```

An empty `{}` is valid for a container (it just yields an empty one) - unlike `T[]`, the type
carries no length to infer.

> **Element types and conversions.** Elements follow CFlat's normal conversion rules: widening
> (e.g. `int` -> `i64`) is implicit, but there is **no implicit down-conversion**. The container
> paths resolve `add`/`set` by overload, so a narrowing element literal does not match -
> `list<float> = {0.1}` (the literal is `double`) and `list<u8> = {255}` are rejected. `1.5`
> is exact in `float`, so `list<float> = {1.5}` is accepted.
> String literals are the one special case: they are coerced to `string` for `string` elements.

---


## Const

`const` is enforced. A CFlat type is one word (`int`, `int*`, `list<int>`, `T`), and `const`
applies to the **whole word**, transitively: everything reached through a const word is read-only.

```c
const int x = 3;              // x is read-only
const int* p = &x;            // = const (int*): p cannot be reseated AND *p, p[i] are read-only
(const int)* q = &x;          // const on the inner word only: q++ is fine, *q = 1 is refused
const(int)* r = &x;           // same type as (const int)*
(const int*)* pp = &p;        // pp reseatable, *pp fixed, **pp read-only
```

A spelled const always covers a level and every level inside it. A type shows as `const W` when
every level is const, as `W` when none is, and otherwise as `(const Inner)` followed by the
remaining `*`s. Two spellings are refused: east const `int const*` and the trailing pointer const
`int* const`. A C++ type that has a const pointer level with no CFlat spelling (such as an
`int* const` field) is still enforced, and is shown in C++ spelling. `using` keeps the const word
whole: `using CStr = (const char)*;` is a reseatable view, and `const IntPtr` with
`using IntPtr = int*;` is exactly `const int*`.

**Const objects.** A const local, global, or by-value parameter must be initialized. Any write to it
is refused: `=`, compound assignment, `++`/`--`, taking a mutable pointer, a mutable `alias` / `T*`
argument, or an explicit `move` (because `move` nulls its source). An implicit last-use consume is
still allowed. Top-level const is not part of a function's type, so `f(const int)` and `f(int)` are
the same function.

**Const fields and transitive structs.** A `const` field can be written only during construction:
its field default, a brace-init element, or the constructor. A struct with a const field cannot be
whole-assigned (`s = t;`), although copy and move construction stay legal. `const S s` is deep:
with a pointer field `p`, `*s.p = 5` is refused too. C++ is shallow here.

**Conversions and casts.** Adding const is implicit everywhere: initialization, assignment,
arguments, return, and brace elements. Dropping const is refused everywhere except through an
explicit C cast, which may add or remove const at any level; there is no `const_cast`. Multi-level
conversions follow C++ `[conv.qual]`. `(const T)*` converts to `(const void)*`, never to `void*`.
Calls into `extern` C prototypes and C++ functions obey the same rules. For example, a
`(const int)*` cannot be passed to a C `int*` parameter.

```c
int v = 1;
(const int)* ro = &v;         // add: implicit
int* rw = ro;                 // refused: the conversion discards const
int* rw2 = (int*)ro;          // explicit cast: allowed
```

**String literals** have type `(const char)*`, and `auto s = "x";` deduces `(const char)*`.
`char* s = "x";` is refused, and so is passing a literal to a mutable `char*` parameter. A literal
still converts to `string` and to a C++ `const char*` converting constructor.

**Read-only methods.** On a const object, or through a pointer to const, only read-only methods can
be called. Read-only-ness is inferred from the method body: writing a field counts, and so does
writing through a pointer field, because const is transitive. A trailing `const` after the
parameter list asserts it, as in C++:

```cflat
struct Counter
{
    int n = default;
    int get() const { return n; }   // inside, this is (const Counter)*
    void bump() { n++; }
};
```

A method marked `const` that writes `this` is refused, and so is returning a mutable pointer into
`this` from it. Unmarked methods keep the inferred answer. Receiver const is not part of the
signature: `get()` and `get() const` are the same method. Trailing `const` is refused on free
functions, lambdas and extern prototypes.

Interface methods have no body, so they must spell `const` to be callable on a const interface
receiver (`const IFoo`, `const IFoo*`, `const alias IFoo`). A method implementing a const interface
method must be read-only, marked or inferred.

**Generics.**
- `const` directly on a generic type argument is refused, at every site. That covers declarations,
  `new`, explicit call arguments, `using`, and nested arguments, and also an alias that names a
  const word (`using CI = const int; list<CI>`). The error is
  `'const' is not allowed on a generic type argument; use it on the pointee ('const T*') or on the declaration`.
  Containers own mutable slots, which is why C++ `vector<const T>` is also ill-formed. Put the
  const on the pointee instead.
- Pointee const is legal and keys its own instantiation. `list<(const char)*>` and `list<char*>`
  are distinct types, and `typeof` shows `list<(const char)*>`. A view of const elements does the
  same: `Box<(const int)[]>` is not `Box<int[]>`, and a write through the element (`v[0] = 1`) is
  refused inside the body. A view of pointers (`(const int)*[]`) still keys as its non-const form.
- Inside a generic body, `const T` is whole-word const over T. With `T = int*`, `const T` is
  exactly `const int*`, so the C++ `int* const` gotcha does not exist.
- Deduction strips only top-level const. `id(c)` with `const int c` gives `T = int`, while
  `id(cp)` with `(const int)* cp` gives `T = (const int)*` (and a string literal gives
  `T = (const char)*`); `id(cv)` with `(const int)[] cv` gives `T = (const int)[]`.
- `const` on a type parameter itself (`struct Box<const T>`) is refused with the same message.

```c
struct Cell<T> { T v = default; };
int n = 1;
Cell<(const int)*> c = { v = &n };   // legal: pointee const
// *c.v = 2;                         // refused: reached through a pointer to const
// list<const int> bad;              // refused: 'const' is not allowed on a generic type argument
```

**Function types.** A `function<>` or `Lambda<>` parameter or return carries its pointee const
(`function<int((const char)*)>`), and so does a C function pointer. Identity is exact, as in C:
`function<int((const char)*)>` and `function<int(char*)>` are different types, and neither converts
to the other (refused with the conversion-discards-const error). A function name binds with its
declared parameter consts, so `int f(const char* s)` binds `function<int((const char)*)>` only.
A call through the value returns the declared pointee const and checks its arguments against the
declared parameters. C++ function types are not covered yet.

**`is_assignable(T)`** is a compile-time intrinsic that is false when `T` is a CFlat struct holding
a `const` field anywhere in its by-value layout, or an imported C++ class clang refuses to assign
from both a non-const lvalue and a non-const rvalue (deleted, inaccessible or ambiguous `operator=`;
a move-only class stays assignable). Core containers relocate elements by construction
and guard only in-place reassignment (`list<T>.sort()`), so `list<S>` works for a const-field `S`
until an assigning method is called. It sits with `is_unique(T)` and
`is_copyable(T)` under Generics.

**`is_const(T)`** is a compile-time intrinsic, the const counterpart to `is_pointer(T)`. For a
pointer `T` it answers for the pointee: `(const int)*` gives 1, `int*` gives 0. For an
array-view `T` it answers for the element: `(const int)[]` gives 1 (its own instantiation),
`int[]` gives 0. For any other `T` it answers for `T` itself, which a generic argument never carries
(`const` is refused there), so in a generic body only pointee const shows. Deduction strips
top-level const first, so `f(c)` with `const int c` gives 0, while `f(cp)` with `(const int)* cp`
gives 1. On a concrete type name outside a generic it gives the same answer
(`using CS = const char*; is_const(CS)` is 1). Use it under `if const`:

```c
int pick<T>(T x) { if const (is_const(T)) return 7; else return 3; }
```

---


## Functions & Core Collections

### Overloading

Multiple functions can share a name and are resolved by argument types.
```cpp
bool Test(const char* name, float actual, float expected) { ... }
bool Test(const char* name, bool actual,  bool expected)  { ... }
```

### Default Parameters

Parameters can have default values; the compiler generates the matching overloads automatically.
```
sum(1, 2);  // 23  (z=20)
```


### Named Parameters

Arguments can be passed by name, in any order:

```c
int sum(int x, int y, int z) { return x + y + z; }

int a = sum(x: 1, y: 2, z: 3);         // in order
int b = sum(z: 3, x: 1, y: 2);         // out of order
int c = sum(x: 1, y: 2, 3);            // mixed with positional
```

### Returning Multiple Results

A function returns a single value, so to hand back several results, return one and pass the
rest as **out-parameters**. The sanctioned pattern: return one array (an `array<T>` for a fresh
heap array, or a `T[]` view the caller already owns), pass any extra arrays as `T[]`
out-parameters, and pass scalar outputs as `T*` out-parameters.

```c
// Returns the summed array; also reports how many elements it touched via an int* out-param.
void compute(double[] a, double[] b, double[] outResult, int* outSteps)
{
    int i = 0;
    while (i < 1024) { outResult[i] = a[i] + b[i]; i = i + 1; }
    *outSteps = 1024;
}
```

Each `T[]` parameter carries a **noalias** contract - distinct `T[]` values address distinct
whole allocations, so the compiler stamps the `noalias` attribute on every `T[]` argument
(each also gets its own alias scope). A scalar `T*` out-param does **not** carry noalias, which
is correct: it points at a single cell, not a whole buffer.

This noalias guarantee is a general property of `T[]` (it lets the optimizer reason about
disjointness without runtime overlap checks - see [HPC.md](HPC.md) for how the loop vectorizer
exploits it), not something specific to high-performance code.

`T[]*` (pointer-to-array-view) and `T[N]*` (pointer-to-fixed-array) are **not valid types**;
the compiler reports an error pointing at this pattern. Use the out-parameter form above
instead.

#### Returning a tuple of array-views

When returning several arrays is cleaner than out-parameters, a tuple element may itself be a
`T[]` array-view: `(T[], T[])` (sugar) or the explicit `tuple<T[], T[]>`. Each element keeps the
array-view noalias contract, so destructuring the result into locals yields views the optimizer
can still prove disjoint (each destructured local gets its own alias scope).

```c
// Split a buffer into two views and return both at once.
(int[], int[]) halves(int[] a, int n)
{
    int[] lo = a;            // (illustrative - real code would slice)
    int[] hi = a;
    return (lo, hi);
}

(int[] x, int[] y) = halves(view, n);   // x and y are noalias array-views
```

Only the bare `T[]` form is allowed as a tuple element or generic type argument; a sized
`T[N]` or a pointer-to-array `T[]*` is rejected with a clear message (use `T[]`, or the
out-parameter pattern above).

### Forward References

Functions can be called before they are defined - no forward declarations needed. Mutual recursion works out of the box:

```c
bool isEven(int n)
{
    if (n == 0) return true;
    return isOdd(n - 1);    // isOdd defined below
}

bool isOdd(int n)
{
    if (n == 0) return false;
    return isEven(n - 1);
}
```

Structs and classes can be declared in any order too: a type held by value (a field, a fixed array element, a generic argument stored inside) may be declared below the type that holds it. Only a by-value cycle (`A` holds `B`, which holds `A`) is an error; use a pointer to break it.

### Inline Return-Block Functions (Experimental)

A function whose body is a single `return { ... };` is inlined at every call site. The `return` statement inside the block exits the **caller**, not the function. This enables assert-style helpers:

```c
inline bool Assert(const char* name, int actual, int expected)
{
    return {
        if (actual != expected)
        {
            printf("%s failed.\n", name);
            return false;   // returns false from the function that called Assert
        }
    };
}

bool runTest()
{
    Assert("check1", compute(), 42);  // exits runTest early if it fails
    Assert("check2", other(),   10);
    return true;
}
```

### Function Pointers

CFlat has two callable types - choose by whether the callable must capture state:

| Type | Layout | Captures? | Use it for |
|------|--------|-----------|-----------|
| `function<R(Args)>` | thin: an 8-byte bare C function pointer `R(*)(Args)` | No | C-ABI callbacks and non-capturing callables. This is the type you hand to real C APIs. |
| `Lambda<R(Args)>` | fat: a 16-byte owning closure `{code, env}` | Yes | Capturing lambdas and stored callbacks that close over state. An owning value type (moves by default - see [Ownership](#ownership--lifetime)). |

Use `function<ReturnType(ParamTypes...)>` for a thin function pointer. The bare `function` keyword infers the type from the assigned function:

```c
int add(int a, int b) { return a + b; }
int mul(int a, int b) { return a * b; }

function<int(int, int)> f = add;
f(3, 4);    // 7

f = mul;
f(3, 4);    // 12

function g = add;   // inferred type
g(1, 2);            // 3
```

Function pointers can be passed as arguments:

```c
int apply(function<int(int, int)> f, int a, int b) { return f(a, b); }

apply(add, 5, 6);   // 11
```

**Converting between the two:**

- A thin `function<T>` converts implicitly to a fat `Lambda<T>` - the bare pointer is stored with a null environment, so no captured state is added.
- A `Lambda<T>` does **not** convert implicitly to `function<T>` (a closure that captures has no C-ABI representation). Use the explicit member `fn.toFunction()`, which returns the bare code pointer when the closure does not capture, or `nullptr` when it does - the caller null-checks:

```c
Lambda<int(int)> add1 = makeAdder(1);            // may or may not capture
function<int(int)> c = add1.toFunction();      // bare ptr if non-capturing, else nullptr
if (c != nullptr) { passToCApi(c); }
```

> **Passing a function to C code.** A `function<T>` *is* a bare C function pointer, so a non-capturing named function or non-capturing lambda passes directly to a C function-pointer parameter (`qsort`, a Win32 `WNDPROC`, ...). A capturing closure (`Lambda<T>`) cannot cross the C ABI; convert it with `.toFunction()` and null-check, or pass state through a `void* userdata` channel. Win32 callbacks should also be marked `stdcall`. See [C Interop: passing a CFlat function as a C callback](C_INTEROP.md#passing-a-cflat-function-as-a-c-callback).

### Lambdas

Anonymous functions use C#-style arrow syntax. Capture is automatic - the lambda body is scanned at compile time and outer variables are captured without an explicit capture list. **The target type decides the representation:** a non-capturing lambda can become either a thin `function<T>` or a fat `Lambda<T>`; a **capturing** lambda must become a `Lambda<T>` (assigning one to a thin `function<T>` is a compile error, since a C function pointer cannot carry captured state).

**Non-capturing lambda** - captures nothing; works identically to a named function and fits a thin `function<T>`:

```c
function<int(int, int)> add = (int a, int b) => { return a + b; };
add(3, 4);   // 7

// Passed inline as an argument
apply((int a, int b) => { return a * b; }, 5, 6);   // 30

// Zero-parameter
function<int()> getK = () => { return 42; };

// Full control flow inside the body
function<int(int)> sign = (int x) => {
    if (x > 0) return 1;
    if (x < 0) return -1;
    return 0;
};
```

**Return type from the body** - a lambda with no `Lambda<...>` or `function<...>` target takes its return type from its body. Every `return` must give the same type. An unsuffixed literal counts as its generic type (`int`, `long` for an `L` suffix, `double` for a decimal literal), so `return 1;` and `return 2;` agree, and a constant expression such as `-1` or `100 + 100` is typed the same way. `return 1;` with `return 2L;` or `return 2.5;` is refused at the `return` that differs, and so is a value `return` mixed with a bare `return;`. A body with no value return is `void`, and an expression body is its one value. A lambda that returns a lambda, an array view or a fixed array needs a `Lambda<...>` target, and so does one that returns only `nullptr`. A literal with a target is typed by that target, and a literal with no target takes its return type from its own body, even when written inside a targeted literal. The inferred type is a value type, as C++ `auto`: `return l[0];` copies the element and gives no alias. An expression body whose value cannot be returned that way, such as `() => l[0]` for an element with a destructor or a fluent `() => b.with(4)` that returns an `alias`, is `void` and runs as a statement; a block body with `return` refuses it. A body that gives a fresh allocation, or a `?:` / `??` whose every non-null arm owns, returns `move T*`.

```c
auto add1 = (int x) => { return x + 1; };                     // Lambda<int(int)>
auto twice = (int x) => x * 2;                               // Lambda<int(int)>
auto bad = (int x) => { if (x > 0) return 1; return 2.5; };  // error: 'double' vs 'int'
```

**Generic callables** - a generic function takes a lambda through `Lambda<U(...)>`, a bare `F` (a named function works too), or `Lambda<move U*(...)>` for an owning pointer return, which binds `U` to the pointee. A named function offers its signature only when no other argument declares `F`; an overloaded or defaulted function needs a `function<>` variable. Between overloads, the callable's `move` / `alias` return picks the slot that matches it:

```c
U apply<U>(Lambda<U(int)> f) { return f(3); }
int call<F>(F f) { return f(4); }
U takeOwned<U>(Lambda<move U*()> f) { move U* p = f(); U r = *p; delete p; return r; }

int a = apply((int x) => x * 2);        // 6
int b = call(dbl);                      // dbl: a named int(int) function
int c = takeOwned(() => new int(7));         // 7; `Lambda<U()>` with a `new` body is refused: write `move U*`
```

**C++ algorithms** - a C++ template that takes a lambda and returns it (`std.for_each`) can be called as a statement, bound with `_ =`, or bound to `auto` or a `Lambda<...>`:

```c
std.vector<int> v = default;
v.push_back(3); v.push_back(1);
int total = 0;
int* sum = &total;
std.for_each(v.begin(), v.end(), (int a) => { *sum += a; });   // total == 4
std.sort(v.begin(), v.end(), (int a, int b) => a > b);         // 3, 1
int n = std.count_if(v.begin(), v.end(), (int a) => a > 2);    // 1
```

**Value capture** - primitives and pointer types are copied into the closure at lambda creation time. Writes to that captured copy persist across calls, while changes to the outer variable do not affect it and writes inside the lambda do not change the outer variable. A capturing lambda is a `Lambda<T>`:

```c
int offset = 10;
Lambda<int(int)> addOffset = (int x) => { return x + offset; };
addOffset(5);   // 15
offset = 99;    // does NOT change the captured copy
addOffset(5);   // still 15
```

**Recursion** - inside a lambda, the name of the local variable it initializes or is assigned to is the lambda itself, not a capture. It keeps working after the closure is returned, moved, stored, or the variable is rebound:

```c
Lambda<int(int)> fib = (int n) => { if (n < 2) return n; return fib(n - 1) + fib(n - 2); };
fib(10);        // 55
```

The local's name also hides a struct field of the same name inside the lambda. Assigning the name in the body changes it for that call only.

A `Lambda<T>` declared without an initializer is null. Calling a closure that is provably null is a compile error; any other call through a null `Lambda<T>` prints `call through a null Lambda<...>` to stderr and aborts. Capturing a closure that is still null is also an error when the body always calls it.

Pointer captures copy the pointer value - both the lambda and the outer code share the same pointed-to memory:

```c
int* p = new int;
*p = 42;
Lambda<int()> read = () => { return *p; };
*p = 77;
read();   // 77 - both sides access the same heap cell
```

**Reference capture** - non-pointer struct and class values are captured by reference, and that includes the owning containers (`list<T>`, `dictionary<K,V>`, `queue<T>`, `stringbuilder`, ...), which are ordinary structs. The lambda holds a pointer to the outer variable; mutations on either side are immediately visible to the other:

```c
struct Counter { int value = 0; };

Counter c;
Lambda<void()> inc = () => { c.value = c.value + 1; };
inc(); inc(); inc();
c.value;   // 3 - lambda mutations are visible in the caller

c.value = 10;   // outer mutation
inc();
c.value;   // 11 - outer mutation was visible inside the lambda
```

**String and closure capture** - a captured `string` or `Lambda<T>` is borrowed like a struct when the compiler can see that the closure stays in the function that creates it. Otherwise the closure gets its own `string`: moved in where the closure certainly leaves (`return`, a store into a global or through a pointer, a `move` parameter), copied in every other case.

A string that the function still needs is copied, not moved: one used where the closure cannot have left yet (`if (c) { return f; } use(s);`), and one captured by a closure stored in a local struct, array or `list` of the same block that is declared before the string. Only a use that can follow a leave is an error.

An expression that reads the string and may also run a closure that writes it (`s + g()`, `show(s, () => { s = ...; })`) reads a temporary copy, so the value read stays valid; the write is seen after it. Where a pointer into the string is kept (`(const char)* p = s.data();`), a closure that writes the string gets its own copy instead, so its writes do not reach the string. So does a closure that assigns to a captured `Lambda<T>`.

The compiler sees that a closure stays when it is

- called, or kept in a local that is only called, compared or assigned;
- kept in a local struct, array or `list` that is declared after the string and is not itself copied, passed on or returned;
- passed to a function or method that only calls it, in this file or in an imported `.cb` file. Every function the name can mean counts: one overload that stores its parameter, or passes it to code the compiler cannot read, means a copy. A non-generic function of the standard library counts as unreadable.

```c
import "list.cb";
list<Lambda<int()>> kept = default;
void each(int n, Lambda<void(int)> f) { for (int i = 0; i < n; i++) { f(i); } }   // only calls f
void keep(Lambda<int()> f) { kept.add(f); }                                      // stores f

string log = "";
each(3, (int i) => { log = log + "x"; });   // stays: log is now "xxx"

string name = "ab";
keep(() => name.length());                  // may outlive name: it has its own copy
name = "abcd";
kept[0]();                                  // 2
```

To be independent of that rule, write the copy yourself (`string c = name.copy();` and capture `c`) for a snapshot, or put the string in a struct to share it. After a closure took a string by move, using the string is a compile error that names this copy.

**While it runs** - the body of a closure may replace, clear or delete the variable or field that holds the closure (`btn.h = () => { btn.h = default; use(k); };`): its captures stay valid until the last running call of it returns, and are released then. The same holds for a function that received the closure as an argument and calls it again. It covers what the compiler can follow from the body: a release behind a function pointer, an interface call or C++ `std::function`, or by another thread, is not seen, so copy the captures you still need to locals first. A body that has let go of its own closure and then calls `exit()` does not run the destructors of its captures, as `exit()` runs none of live locals. Do not abandon a fiber (`ucontext`) in the middle of such a call.

**Lifetime constraint** - a lambda that borrows a local variable is *bonded* to it. Where such a lambda leaves, it takes the variable with it: the value is moved into the closure, and a later use of the variable is a compile error. What the function does not own cannot be taken, so a borrowed parameter needs a written copy:

```c
Lambda<int()> counter()
{
    Counter c;
    return () => { c.value = c.value + 1; return c.value; };   // c moves into the closure
}

Lambda<int()> lengthOf(string s)
{
    // return () => { return s.length(); };   // compile error: copy it first: 'string c = s.copy();'
    string c = s.copy();
    return () => { return c.length(); };
}
```

A type that cannot be copied (it owns a pointer and has no `copy()`) cannot be captured by a lambda that leaves. The lambda can be freely passed to functions called within the same scope.

---


## Generics/Templates & Ownership

Generics are resolved at compile time (monomorphization - no runtime overhead).

### Generic Structs

```c
struct Box<T>
{
    T value = default;
};

struct Pair<K, V>
{
    K first  = default;
    V second = default;
};

Box<int> intBox = default;
intBox.value = 42;

Pair<int, float> p = default;
p.first  = 1;
p.second = 3.14f;
```

A type argument's pointee or element const is part of the instantiation: `Box<(const int)*>` and
`Box<(const int)[]>` are distinct from `Box<int*>` and `Box<int[]>`, and the body enforces that const.

### Value Generic Parameters

A generic may declare a compile-time value parameter by writing an integral primitive followed by
its name. `const` is not written because it is implied by this position:

```c
struct Buf<T, int N> where N > 0
{
    T[N] items = default;
    int cap() { return N; }
};

Buf<int, 8> fixed = default;
Buf<int, CAP * 2> fromDefine = default;
```

Value parameters may be constrained with a compile-time predicate such as `where N > 0`; the
predicate must fold to a nonzero value. Type and value constraints may be mixed, for example
`where T : IShow<T>, N > 0`.

Value arguments are constant expressions that must fold at compile time. The closing `>` ends the
generic argument list, so comparisons must be parenthesized, as in `Buf<int, (A > B)>`. The folded
value determines the specialization identity: `Buf<int, CAP * 2>` and `Buf<int, 16>` are the same
instantiation when `CAP` is `8`. Value parameters use integral primitives only: `char`, `short`,
`int`, `long`, `bool`, `i8`, `i16`, `i32`, `i64`, `i128`, `u8`, `u16`, `u32`, `u64`, `u128`.

A value argument may name a `-D` define or a file-scope `const` integer global as well as a
literal, so `Buf<int, CAP>` and `Buf<int, LANES * 2>` both work. A `const` integer declared inside
a `namespace` does not fold in a value argument - only file-scope ones do.

Specialization uses `if const` in the generic body, including at member scope; CFlat does not use
C++-style partial specialization.

A **trailing** value parameter may carry a default, written after `=` as a constant expression:

```c
struct DefBuf<T, int N = 4>
{
    T[N] items = default;
    int cap() { return N; }
};

DefBuf<int>    omitted = default;   // N = 4
DefBuf<int, 4> spelled = default;   // the SAME type as DefBuf<int>
DefBuf<int, 8> wider   = default;
```

Omitted trailing arguments are filled from the declared defaults, and the instantiation identity
canonicalizes the other way: a trailing argument spelled exactly as its default is dropped from
the mangled name, so `DefBuf<int>` and `DefBuf<int, 4>` are one instantiation and both print as
`DefBuf<int>`. Only VALUE parameters may carry a default, only trailing ones may, and the default
must fold at compile time - a default on a parameter followed by an undefaulted one is rejected at
the declaration, and a use site that omits an undefaulted parameter is rejected at the use.

Two limits are worth stating. A value parameter cannot be combined with a parameter pack
(`struct Bag<int N, T...>` is rejected at the declaration), and a value predicate in a `where`
clause works on generic structs, classes and functions but not on interfaces, which have no
`where` clause of their own.

### Generic Functions

```c
T ExtGet<T>(Container<T> container)
{
    return container.Get();
}
```

### Generic Type Constraints

Use `where T : IInterface` to require that a type parameter implements an interface. The constraint is checked at the instantiation site:

```c
interface IMaxComparable<T> { int CompareTo(T other); };

T maxOf<T>(T a, T b) where T : IMaxComparable<T>
{
    return a.CompareTo(b) >= 0 ? a : b;
}
```

### `is_pointer(T)` Intrinsic

`is_pointer(T)` is a compile-time intrinsic that returns `1` if `T` resolves to a pointer type in the current generic instantiation, `0` otherwise. Combine with `if const` to branch on element ownership:

```c
void cleanup<T>(T elem)
{
    if const (is_pointer(T))
    {
        delete elem;   // only compiled for pointer instantiations
    }
}
```

---


## Tuples (`core/tuple.cb`)

Tuples are heterogeneous fixed-length sequences. The underlying type is `tuple<T...>` (a variadic generic struct), but CFlat provides concise syntax for all common operations.

### Tuple Type Syntax

`(T1, T2, ...)` is syntactic sugar for `tuple<T1, T2, ...>`. Use it anywhere a type is expected:

```c
(int, float) point = default;
point.item_0 = 3;
point.item_1 = 1.5f;

int n = point.size();   // 2 - number of elements
```

Fields are named `item_0`, `item_1`, ... and can be accessed directly.

### Tuple Construction

A parenthesized expression list `(expr1, expr2, ...)` (two or more elements) constructs a tuple by value. The type is inferred from the elements:

```c
(int, float) p = (3, 1.5f);        // tuple<int, float>
(int, float, bool) t = (42, 2.7f, true);
```

Tuples can be returned from functions:

```c
(int, float) makePoint()
{
    return (3, 1.5f);
}
```

### Destructuring Declaration

A tuple value can be unpacked into named local variables in a single declaration:

```c
(int x, float y) = makePoint();
// x == 3, y == 1.5f

(int a, float b, bool c) = makeTriple();
```

The right-hand side can be any expression that evaluates to a matching tuple type - a variable, a function call, or a construction expression.

#### Inferred entries and the `_` wildcard

An entry may omit its type to have it inferred from the corresponding tuple field, and `_`
discards a slot (no variable is bound; the value stays in the tuple and is freed with it):

```c
(int a, b)   = makePoint();   // b inferred as float
(int a, _)   = makePoint();   // second slot discarded
(_, float b) = makePoint();   // first slot discarded
```

At least one entry must carry an explicit type. A fully type-less `(a, b) = expr;` is
indistinguishable from an ordinary assignment expression, so it is parsed as one (an assignment
to existing variables), not a destructure.

To destructure with no types at all, prefix the pattern with `auto` - it disambiguates from an
assignment expression, so every entry may be inferred or `_`:

```c
auto (a, b)    = makePoint();   // both inferred
auto (x, _, z) = makeTriple();  // middle slot discarded
```

### `ITuple<T...>` Interface

`ITuple<T...>` (in `interfaces.cb`) is a contract for types that can expose their contents as a tuple. Implement it to make a custom type destructurable via its `get()` method:

```c
import "interfaces.cb";

class MyRange : ITuple<int, int>
{
    int lo = 0;
    int hi = 0;

    (int, int) get()
    {
        return (lo, hi);
    }
};

MyRange r;
r.lo = 5;
r.hi = 10;

(int a, int b) = r.get();   // a == 5, b == 10
```

The interface definition is:

```c
interface ITuple<T...>
{
    (T...) get();
};
```

---


## Interfaces & Polymorphism (core/interfaces.cb)

### Defining and Implementing Interfaces

```c
interface IReadable
{
    int Read();
};

interface IScalable
{
    int Scale(int factor);
};

class Counter : IReadable
{
    int count = 10;
    int Read() { return count; }
};

// A class can implement multiple interfaces
class ScaledValue : IReadable, IScalable
{
    int value = 3;
    int Read()            { return value; }
    int Scale(int factor) { return value * factor; }
};
```

> **`class` is required for interface implementation.** Only `class` definitions
> support the `: IFace` base list. A bare `struct` cannot carry an interface list and
> the parser rejects it. Use `struct` for plain data aggregates with no interface
> contracts; use `class` when you need VTable dispatch.

### Interface Names Must Be Unique Within Their Namespace

An interface name must be unique within the namespace it is declared in - defining a
second interface with the same name at the same scope is an error. `core/interfaces.cb`
is implicitly loaded by every compile, so its interface names (`IString`, `IList`,
`IHashable`, `IEnumerable`, and others) already occupy file scope; a file-scope
interface that reuses one of those names collides with the core definition:

```c
interface IHashable { int myhash(); };   // error: collides with core/interfaces.cb's IHashable
```

```
interface 'IHashable' collides with the core library interface of the same name defined
at core/interfaces.cb(96,0) - declare it inside a namespace, or rename it (an interface
name must be unique within its namespace)
```

The core definition site is always shown relative to the compiler install
(`core/interfaces.cb`), not the current working directory, so this text is stable no
matter where the compile is run from.

Fix it by declaring the interface inside a namespace (see [Namespaces &
Modules](#namespaces--modules)) so it no longer shares file scope with the core name, or
by picking a different name:

```c
namespace MyApp
{
    interface IHashable { int myhash(); };   // OK - distinct namespace
};
```

A **bare** `IHashable` still resolves outward to the core interface first, even from
inside `MyApp` - it matches the file-scope name before the enclosing-namespace walk
runs. Spell it qualified (`MyApp.IHashable`) in a base clause or variable type declared
inside the same namespace.

A plain name collision between two user-defined interfaces at the same scope reports the
same rule without the core-specific wording:

```
interface 'IFoo' is already defined at repro.cb(1,0) - an interface name must be unique
within its namespace
```

### Interface Parameters (VTable Dispatch)

A function accepting an interface type works with any implementing class or struct:

```c
int readValue(IReadable reader)
{
    return reader.Read();
}

Counter c = Counter();
readValue(c);   // dispatches via VTable
```

### Interface Fields

An interface may declare **fields** as well as methods. Every implementor must declare a
field of the same name and type; the check runs at the class definition. A field reached
through an interface value is a true lvalue - read it, write it, or write a member of a
nested struct through it:

```c
struct Frame { int width = 0; int height = 0; };

interface IElement
{
    int kind();
    int   tag;       // every implementor must have `int tag`
    Frame bounds;
};

class Button : IElement
{
    int   pad = 0;   // implementors may lay their fields out however they like
    int   tag = 0;
    Frame bounds = default;
    int kind() { return 1; }
};

IElement e = new Button();
e.tag = 7;               // write
e.bounds.width = 100;    // write through a nested struct field
int k = e.tag;           // read
```

There is no indirect call: each field costs one vtable slot holding that implementor's byte
offset of the field, so two implementors with completely different layouts both work. Fields
are inherited by a derived interface exactly like methods, including across several levels.

Reading or writing a field on a **null** interface value (the result of a failed
`as <Interface>`, or a value never assigned an implementation) is caught wherever the
compiler can prove the receiver is null - a plain local, a struct field, an array element,
or a global, checked across straight-line code, branches, and loops. That is a **compile-time
error**, not a crash:

```c
PTagged fv;
fv.tag;   // error: member access on uninitialized interface value 'fv' - 'fv' is never
          // assigned an implementation before this access, so 'fv.tag' would resolve its
          // address through an uninitialized vtable
```

Where the compiler cannot prove it - a parameter, a receiver whose value depends on
information the analysis does not track, or a nested field/array-element path - the access
is accepted, and it faults at run time if the value really is null, exactly as calling a
method on one does. Guard with a null compare (see below) or `?.` before reaching through a
value whose liveness the compiler cannot see statically.

### Generic Interfaces

Generic interfaces may carry fields too (`T value;` resolves to the substituted type).

```c
interface Container<T>
{
    T Get();
    void Set(T value);
};

class Storage<T> : Container<T>
{
    T data = default;
    T Get()           { return data; }
    void Set(T value) { data = value; }
};

Storage<int> s = default;
s.Set(42);
int v = s.Get();   // 42
```

### Interface Inheritance

```c
interface IString : IReadonlyString
{
    void Append(const char* text);
};
```

A derived-interface value converts **implicitly** to any of its ancestor interfaces - on
assignment, as a call argument, when added to a `list<IAncestor>`, and on return:

```c
interface ITipped : IElement { string tip; };      // IElement as above
interface IPress  : ITipped  { string title; };
class Press : IPress { /* tag, bounds, tip, title, kind() */ };

int kindOf(IElement e) { return e.kind(); }

move IElement make()
{
    IPress b = new Press();
    return b;              // IPress -> IElement
}

IPress   b = new Press();
IElement e = b;            // implicit upcast (two levels)
kindOf(b);                 // implicit upcast at the call
```

The conversion rebuilds the fat pointer from the runtime type, so it is correct for
multi-level and multi-parent chains. An exact-interface overload still wins over one that
requires an upcast.

The upcast is purely a type conversion - it does not change ownership. Adding to
`list<IAncestor>` still borrows (never frees) unless the list's element type is
`list<unique IAncestor>`, exactly as for the exact interface type; see
[`unique` Ownership](#unique-ownership).

### `is` and `as` Operators

`is` tests the concrete runtime type of an interface value. It also accepts an **interface**
on the right, which is true when the runtime type implements it (at any depth):

```c
if (e is IPress) { ... }     // does the value behind `e` implement IPress?
```

An interface value can be compared against `nullptr` - a failed `as` yields a null value,
and this is the guard for it:

```c
IPress b = e as IPress;
if (b != nullptr) { printf("%s\n", b.title.data()); }
```

`as` downcasts to a concrete struct pointer or interface; returns `nullptr` if the cast fails:

```c
IShape sc = someCircle;

if (sc is Circle)   // true if sc holds a Circle
{
    Circle* cp = sc as Circle;   // non-null
    printf("radius %d\n", cp->r);
}

// as returns nullptr on mismatch
Square* sp = sc as Square;   // nullptr - sc is a Circle
```

`as` also casts between interface types:

```c
IDrawable d = sc as IDrawable;   // interface-to-interface
```

### Switch on Interface Type

`switch` dispatches on the concrete type held in an interface variable:

```c
IShape shape = getShape();

switch (shape)
{
    case Circle:   printf("circle\n");   break;
    case Square:   printf("square\n");   break;
    case Triangle: printf("triangle\n"); break;
    default:       printf("unknown\n");  break;
}
```

### Interface Value Semantics - Current Limitations

- **An interface value returned from a function must box a HEAP object.** An interface is a
  fat pointer (object ptr + vtable ptr), so boxing a stack local and returning it hands the
  caller a pointer into a dead frame. The direct form is rejected at compile time; the
  two-step form is not detected, so do not write it.

  ```c
  IShape getShape() { Circle c; return c; }              // ERROR - would dangle
  IShape getShape() { Circle c; IShape s = c; return s; } // DANGLES - not diagnosed

  move IShape getShape() { return new Circle(); }        // correct: heap object
  ```

  Boxing a heap pointer into an interface MOVES ownership into the interface value, and
  interface locals are not auto-destructed - the holder must `delete` it. Returning one from
  a non-`move` function is rejected (the caller could not see that it owns the object).

An interface parameter may use the soft keyword `adopt` (`void add(adopt IElement child)`) to
publish an owned box into callee-managed storage. The call must pass a plain interface local that
currently owns its box, or a move-returning interface result; the compiler retires a local's
teardown ownership while leaving the interface readable, so the callee's tree or container becomes
the single owner. `unique` locals and borrowed interface locals are rejected at an `adopt` parameter.

- **`interface*` (pointer-to-interface) is rejected.** You cannot take the address of an
  interface variable. Use a concrete pointer where an indirect reference is needed.

---


## Ownership / Lifetime (`move` keyword)

CFlat uses **context-based ownership**: a local variable owns the pointer it allocates, and a function parameter borrows by default. A struct field owns nothing unless you say so, with [`unique`](#unique-ownership). A **container** of pointers or interfaces (`list<T*>`, `list<IShape>`) borrows its elements by default too - it never frees them - unless the element type itself is marked `unique` (`list<unique T*>`, `list<unique IShape>`); see [`unique` Ownership](#unique-ownership) for the container form and its rules. `get()` and `[]` borrow a live slot, `take()` moves an element out and removes it, and `removeAt()` drops/removes it without returning it.

The `move` keyword on a parameter definition transfers ownership into the callee - the resource is freed when the function returns:

```c
void consume(move Resource* r)
{
    // r is owned here; freed on return
    printf("id=%d\n", r->id);
}

void borrow(Resource* r)
{
    // caller still owns r
    printf("id=%d\n", r->id);
}

Resource* res = new Resource();
consume(res);   // res is automatically nulled in the caller after this call
// res is nullptr here
```

- **Call site is silent** - no annotation required; the caller's pointer is automatically nulled after a `move` call.
- A borrowed parameter may be stored (`void keep(Resource* r) { last = r; }`), but passing a local that still owns its object (a plain `N* x = new N()` or a `unique N* x` local) is an error when the stored pointer would outlive that local and nothing after the call could take it out again: pass the new object directly (`keep(new Resource())`), or declare the parameter `move`.
- `move` is a soft keyword detected by text matching, not an ANTLR token - identifiers named `move` still work.
- For value types `move` is a no-op; ownership semantics only activate on pointer types.

### Assignment (`dest = src`)

Plain `=` is **total over the type on the right** - what a given `dest = src` does is
decided entirely by `T`, not by anything written at the call site:

| `T` is... | `dest = src` does... |
|---|---|
| a copyable owner (`string`, a container, a struct with a synthesized or user `copy()`) | **copies** - `src` is unaffected, `dest` gets its own independent value |
| a non-copyable owner (`unique T*`, `unique <interface>`, a struct holding one) | **moves** - ownership transfers from `src` to `dest`; `src` is consumed (nulled, and further reads follow the use-after-move rules in [Local ownership](#local-ownership)) |
| a borrow (bare `T*`, `alias T*`, a plain interface value) | **aliases** - `dest` and `src` refer to the same object; neither owns it |
| a trivial/value type (a primitive, a POD struct) | **copies** - the ordinary bitwise copy |

In every case **`dest`'s old value is dropped first**, so there is exactly one owner at all
times - reassigning a `unique` field, local, or container slot never leaks the value it held:

```c
unique Resource* a = new Resource();
unique Resource* b = new Resource();
a = b;          // frees a's old Resource, then MOVES b's Resource into a; b is nulled

list<int> l1 = { 1, 2, 3 };
list<int> l2 = default;
l2 = l1;        // COPIES - l1 is untouched, l2 gets its own elements
```

This is the same drop-old-then-store rule already shown for
[Field ownership](#field-ownership-original-form) (`t._root = new Node();` frees the old
node) - it applies uniformly to local reassignment, struct-field stores, and container
element stores; there is no separate "container" or "field" special case to learn.

**The right side runs first.** When it contains a call, `dest = src` (and `+=` and the rest)
evaluates `src` completely before `dest`, the C++17 order. So `l[0] = grow(&l)` stores into the
list as it is after `grow` returned. A C++ class object as `dest` follows the same order. So does a
`dest` that steps a name `src` reads, or the other way round: `a[i++] = a[i]` copies `a[0]` to itself,
and `a[i] = i++` stores 0 into `a[1]`.

#### A `string` read out of a temporary

Reading a `string` - or a `string` field - out of a **temporary** (a call result, a container
accessor result such as `bars.get(0).date` or `fields[0]`, an `alias` return) follows the same
rule by POSITION:

- **In rvalue position** - a function argument, a `+` concat operand, a comparison, a `printf` /
  interpolation operand, a method receiver - the value is consumed inside the full expression, so
  it is a plain **borrow**: no copy, no allocation, no diagnostic.
- **Bound to something that outlives the expression** - a local, an assignment, a struct-field
  store, a brace-init member, a return - it is **copied implicitly**, exactly as `.copy()` would.
  The binding owns an independent buffer, so mutating it never touches the container's element and
  nothing is double-freed. Writing `.copy()` explicitly still works and does not copy twice.

This applies to `string` only, because it is the one owning type with a cheap total deep copy.
Every other owning value read off a temporary is still rejected (`unique T*` fields, structs that
own a resource): those have no safe implicit duplicate, so bind the whole call result to a local
first, or write `.copy()`. Declaring the binding **`alias`** opts out of the implicit copy and keeps
the borrow you asked for, so `alias T a = bars.get(0).date;` (generic `T` instantiated with `string`)
is still rejected at the binding, and a named `alias` string local is still rejected at a field store -
copying either one silently would make a second owner. `alias` qualifies pointer types only: `string`
is a primitive, so `alias string` is a compile error in every position (return type, local, parameter,
field, global); write plain `string` instead.

### Moving into a `move` parameter: the slot rule

A `move T*` parameter is a **sink** - the callee takes ownership and is free to `delete` it. The
argument therefore has to be something this function actually owns. Handing a sink a pointer
PARAMETER that was only borrowed is rejected, whether or not `move` is spelled:

```cflat
void sink(move Node* q) { delete q; }

void f(Node* n)
{
    sink(move n);   // ERROR: cannot move borrowed parameter 'n' into move parameter 'q' of 'sink'
    sink(n);        // ERROR: same transfer, no keyword
    Node* p = n;
    sink(move p);   // ERROR: 'p' is a borrowed pointer copied from parameter 'n'
}
```

The caller may still own that pointer and will free it at its own scope exit, so the callee's
`delete` is a double free.

**The fix is to move out of the owning SLOT**, not out of the borrow. A field, an array element or
a container slot reached THROUGH a borrowed pointer is a real owner, and the move nulls it, so
exactly one release happens:

```cflat
void detach(Parent* parent, int i) { sink(move parent->children[i]); }  // OK - slot is nulled

struct Tree
{
    Node* _root = nullptr;
    void clear() { sink(move _root); }        // OK - `_root` is this object's owning slot
};

void freeSubtree(move Node* n)
{
    for (int i = 0; i < n->count; i = i + 1) freeSubtree(n->children[i]);  // OK - implicit slot move
    delete n;
}
```

A local copied out of a field (`int* p = t->buffer;`) copies the SLOT, not the parameter, so it is
accepted as well - that is the usual "null the fields, then free them" teardown shape.

Two details worth knowing:

- **The slot is nulled before the callee runs**, so the callee sees null and any replacement it
  stores into the slot survives the call.
- If the function really does own the pointer, say so in its signature (`void f(move Node* n)`);
  then `sink(move n)` is a genuine transfer and is accepted.

Provenance the compiler cannot prove is accepted, as everywhere else in the ownership checks -
the rule rejects only what it can show is a borrow.

### `move` Return Type

`move T*` on a function's return type declares that the caller receives ownership of the returned pointer - the caller is responsible for freeing it (or passing it along).

```c
// Caller receives ownership - pointer freed when r goes out of scope
move Resource* createResource(int id)
{
    Resource* r = new Resource();
    r->id = id;
    return r;   // OK: new-allocated, caller owns it
}

// Forward ownership through a move parameter
move Resource* forwardResource(move Resource* r)
{
    return r;   // OK: r is a move parameter - already owned
}

{
    Resource* r = createResource(7);
    // r is owned; freed at end of scope (destructor called once)
}
```

**Rules at return sites** - the compiler enforces that the returned expression is genuinely owned. The last two rows depend on the *declared return type*, so it is spelled out per row:

| Returned expression | Declared return type | Allowed? |
|---|---|---|
| Result of `new` | `move T*` | Yes |
| `move` parameter | `move T*` | Yes |
| Result of another `move T*`-returning call | `move T*` | Yes |
| Borrowed parameter (`Resource* r`) | `move T*` | **Error** - returned expression is not owned |
| `nullptr` | `move T*` | Yes (no ownership transferred) |
| `return new T()` | value struct `T` (not `T*`) | **Error** - returning a pointer where a value is declared |
| `return new T()` | bare pointer `T*` | **Error** - use `move T*` or `alias T*` |

```c
move Widget* leak(Widget* w)
{
    return w;   // compile error: returned expression is not owned
}
```

A **bare pointer return of a fresh allocation** is a deliberate anti-leak error: a bare `T*` return gives the caller no ownership signal, so a forgotten `delete` is a silent leak. The two remedies name themselves in the diagnostic:

```c
Holder* make() { return new Holder(); }        // error: bare 'Holder*' gives no ownership signal
move Holder*  makeOwned()  { return new Holder(); }   // OK: caller owns it (adopt with `unique Holder* x = makeOwned();`)
alias Holder* makeBorrow() { return new Holder(); }   // OK: ownership tracking off; caller frees it by hand
```

Returning `new T()` where the declared return type is the *value* struct `T` (not `T*`) is rejected for the same family of reasons - that is returning a pointer where a value is declared; declare the return type `T*` (or `move T*`), or dereference to return a copy.

- **Local variable propagation**: assigning the result of a `move T*` call to a local variable transfers ownership - the local is freed at scope exit just like a `new`-allocated pointer.
- **Forwarding**: a `move T*` function can return a `move` parameter directly; the cleanup that would normally run at scope exit is suppressed so the resource isn't freed prematurely.

### `alias` Return Type (borrow)

`alias` is the dual of `move`. For an **owning struct value type** (a struct with a destructor, e.g. one holding a `string` field), there are three return forms:

| Return form | Meaning | Caller frees? |
|---|---|---|
| `move T` | by value, ownership transferred out | yes |
| `T` | by value, **owning** (default) | yes |
| `alias T` | by value, **borrow** - the source still owns the storage | **no** |

A plain by-value return is owning by default - the caller receives a value it must (and does) free. Use `alias` when the returned value only *borrows* storage that something else keeps owning, such as a collection accessor that hands back an element the collection still holds:

```c
struct list<T>
{
    // The element stays owned by the list, so the returned value must not be
    // freed by the caller. `alias` says so; the caller may read it, and uses
    // `.copy()` to take an independent owned copy.
    alias T get(int index) { return _data[index]; }
}
```

`alias` returns a **value**, not a pointer, so it does not reintroduce a dangling reference by itself. It only says "this value does not own its interior buffers." This lets an accessor stay cheap (no per-read copy) while keeping ownership honest.

**What the compiler does with an `alias` result:**

- **Unbound temp read** (`toks.get(0).text.length()`) - the borrow is read and never freed; the collection frees its element once. (A plain owning return in the same position is instead destructed at end-of-statement, so neither leaks nor double-frees.)
- **Bound to a local** (`Token t = toks.get(0);`) - `t` is marked a borrow; its scope-exit destructor is suppressed so it does not double-free the collection's buffer.
- **Escapes are compile errors.** An `alias` value cannot outlive its source, so the following are rejected (the fix is `.copy()`, which takes an independent owned value, or declaring the function itself `alias` to pass the borrow through):

```c
struct Holder { Token tok = default; };

Token first(list<Token> toks)   { return toks.get(0); }   // error: returning an 'alias' value
void  stash(list<Token> toks, Holder h) { h.tok = toks.get(0); }   // error: storing an 'alias' value into a field
```

**Notes:**

- `alias` is a soft keyword detected by text matching, not an ANTLR token - identifiers named `alias` still work.
- `alias` applies to **owning struct value types**. `string` (and closures) are excluded: they carry a runtime owned bit that already clears on a borrow return, so `return someList.get(i)` for a `string` is safe without `alias`.
- The discriminator for choosing `alias`: tag it when the source **still owns** the element after the call (a peek, like `list.get`). If the call **consumes/releases** the element (the source no longer owns it, like `channel.receive`/`pop` whose producer side is `push(move T)`), leave it owning.

### `alias` Parameter (borrow of the caller's object)

`alias` on a **non-pointer parameter** makes it a borrow of the caller's object rather than a
by-value copy: it is passed as a pointer to the caller's storage.

```c
void bump(alias Row r) { r.value = r.value + 1; }   // writes the CALLER's row
Row* addressOf(alias Row r) { return &r; }          // the CALLER's address, safe to return
```

- **Writes reach the caller.** A plain by-value parameter is a copy and writes stay local.
- **`&param` is the caller's address**, so it may be returned, stored into a field or a global,
  and passed on to a `T*` parameter. The caller's storage is not frame-local, so no escape
  diagnostic fires. Its lifetime is still the caller's - the usual borrow discipline applies.
- **The borrow owns nothing**: no destructor runs at the callee's scope exit.
- `alias T*`, `alias T[]`, interface and `function<>` parameters are unaffected - those spellings
  already name a borrow in their own representation.
- **A function with a by-value `alias` parameter cannot be used as a function pointer.**
  `function<>` / `Lambda<>` types have no spelling for the reference ABI, so an indirect call
  would pass the value where the callee expects an address; the binding is rejected with a
  diagnostic that names `T*` as the remedy.
- **An rvalue argument is materialized and destructed by the caller.** A literal, a converted
  value or a call result has no storage to borrow, so the caller spills it into a slot and passes
  that slot's address - exactly like binding a C++ `const&` to a temporary. The temporary is
  destructed at the end of the full expression, so `f(makeOwner())` frees the owner once.

**Self-aliasing caveat.** Because the parameter is a pointer to the caller's object, that object
may be storage the callee itself owns and can reallocate - most commonly a slot of the container
being called:

```c
d.add(d.keyAt(j), v);        // the borrowed key IS a slot of d's own key array
s.add(s.elementAt(j));       // likewise for hashset
```

`dictionary.add/set` and `hashset.add` handle this: each takes an independent `key.copy()` before
the call that can rehash, and reads only that copy afterwards, so growing the table cannot leave
the borrow dangling. Any user container with the same shape - an `alias T` parameter read after a
reallocation the same method performs - must do the same, because the borrow is a plain pointer
and the compiler does not track it across the free. `list`, `queue`, `stack` and `channel` take
their element by value or by `move`, so the copy already happens at the call site.

**Inference and mixed returns for owning value structs.** When a function returns an owning struct *by value* whose type transitively owns a `unique` pointer, the compiler analyses every return to decide whether the caller frees the result:

- **A uniform borrowed-parameter return infers `alias`.** `Holder passthru(Holder h) { return h; }`, where `Holder` transitively owns a `unique` pointer, needs no annotation - every path returns the borrowed parameter, so the compiler infers an `alias` return and the caller does not free the result. Writing `alias Holder` explicitly is equivalent.

- **Mixed returns are an error.** A function that returns a borrowed parameter on one path and a freshly owned value on another is rejected at its definition, because the caller cannot know whether to free the result. The diagnostic names both remedies: make all returns borrowed (`alias Holder`), or make all returns owned (`move Holder`, taking the argument as a `move Holder h` parameter).

```c
struct Payload { int v = 0; ~Payload() {} };
struct Holder  { unique Payload* p = nullptr; };

// error: returns borrowed parameter 'h' on one path and an owned value on another
Holder pick(Holder h, int c)
{
    if (c != 0) return h;              // borrowed
    Holder t = default; t.p = new Payload();
    return t;                          // freshly owned
}
```

- **The gate is ownership, not copyability.** Both the inference and the mixed-return error apply **only** when the returned struct transitively owns a `unique` pointer. A copyable struct with the identical mixed-return shape is completely fine - returning it by value just copies, and there is no ownership to duplicate. Do not read the mixed-return rule as a general ban on returning different values on different paths.

### `bond` Lifetime Keyword

`bond` annotates a function parameter to declare that the return value borrows from it - the caller's variable cannot be replaced or freed while a bonded local exists that refers to it. This catches dangling-reference bugs at compile time with no annotation required at call sites:

```c
// The return value borrows from src; it must not outlive src.
int* Borrow(bond int* src) { return src; }

int a = 10;
int* view = Borrow(&a);   // view is bonded to a
```

**Rules enforced by the compiler:**

| Violation | Error |
|-----------|-------|
| Assign bonded value to a wider-scope variable | bonded value cannot be assigned to `x` - `x` is in a wider scope than its bond source |
| Store bonded value into a struct field or through a pointer | bonded value cannot be stored in a struct field or through a pointer |
| Reassign the bond source while the bond is live | cannot reassign `a` while `view` holds a bonded reference to it |
| Pass bonded value to a `move` parameter | bonded value cannot be passed to a `move` parameter |
| Return a bonded value whose source is a local (not a `bond` param) | returning bonded value whose source `x` is not a `bond` parameter |

**Breaking a bond** - assigning `null` (or `nullptr`) to the bonded variable clears the bond, after which the source may be freely reassigned:

```c
int a = 10;
int* view = Borrow(&a);
view = nullptr;   // bond cleared
a = 20;           // OK now
```

**Propagating a bond up the call chain** - a function that receives a `bond` parameter may return it, and the compiler tags the caller's local as bonded in turn:

```c
int* ForwardBorrow(bond int* src) { return src; }

int a = 10;
int* p = ForwardBorrow(&a);   // p is bonded to a
```

`bond` and `move` are mutually exclusive on the same parameter. `bond` is a soft keyword (text-matched at parse time), so identifiers and methods named `bond` still work in other contexts.

### `unique` Ownership

`unique` is a qualifier on a pointer or interface type. It is legal on a struct field
(the original position), a **local variable**, a **function parameter**, and a **generic
type argument** (`list<unique Circle*>`, `list<unique IShape>`). It is not legal on a
value type (`unique int`, `unique Circle` where `Circle` is not a pointer) - error
`unique requires a pointer or interface type; '<T>' is neither` - and it is not legal
in return position, as a tuple element type, or as an explicit generic-function type
argument (`identity<unique N*>(n)`); transfer out of a return is `move`.

At runtime `unique` costs nothing beyond the pointer it holds: on a LOCAL, PARAMETER or
RETURN type `unique T*` is sugar for the core library type `unique<T>`, a one-field wrapper
whose `sizeof` is exactly a pointer's. A `unique` FIELD keeps the original in-place pointer
representation.

**A `unique` local, parameter or return owns exactly ONE object.** It carries no element
count, so a heap ARRAY may not be stored in one: `unique T* p = new T[n];` (and a later
`p = new T[n];`) is rejected with *cannot store a heap array in unique local 'p':
unique<T> does not own arrays - use 'array<T>'*. Hold a counted heap array in a raw `T*` (which
carries the count and can be handed to a `move T*` sink), in `array<T>`, or in a container.

**Allocation alignment travels in the type.** `alignas(0, N) unique T*` names `unique<T, N>`:
the wrapper frees the block through the aligned deallocator that matches the aligned `new`,
and a `unique<T, 64>` value is a different type from a `unique<T>` - it will not bind to a
plain `unique T*` parameter. The declared clause is still inherited by a direct `new` on the
right-hand side, so the allocation does not have to repeat it. Struct FIELDS, array ELEMENTS and
dereferenced slots (`*pp`) and GLOBAL pointers are bindings for this rule too: the free site reads
the slot's declared type, so storing an over-aligned block into a slot that carries no
`alignas(0, N)` clause is rejected at the store, and so is storing a block whose alignment does not
match a clause the slot does carry. The explicitly spelled `unique<T, N>` seeds a direct `new` with
its own `N`, exactly as the `alignas(0, N) unique T*` sugar does.

#### Field ownership (original form)

A raw pointer field is **not** owned by default - nothing frees it, so it leaks unless you write a destructor. `unique` marks the field as owning, and the compiler-synthesized destructor deletes the pointee for you:

```c
struct Tree
{
    unique Node* _root = nullptr;   // the synthesized destructor deletes _root
};
```

That replaces the hand-written form, which is what you would otherwise have to write:

```c
struct Tree
{
    Node* _root = nullptr;
    ~Tree() { if (_root != nullptr) delete _root; }
};
```

`unique` is **opt-in and additive**: an unmarked `T*` field behaves exactly as it always has. Mark only the fields your struct genuinely owns. It composes with `alignas(slot, alloc)` - the two-argument, positional form of `alignas` that adds an ALLOCATION alignment (`alloc`) alongside the ordinary SLOT alignment (`slot`; `0` means "natural"): `alignas(0, 64) double[] data = default;` over-aligns the heap block to 64 bytes and frees it through the matching aligned path. The same `alignas(0, N)` on a declaration is inherited by a direct `new` on its right-hand side, so the `new` itself does not need to repeat it, and it is honored across the three escapes the compiler tracks: a `unique`/owning FIELD (as above), a `move` PARAMETER, and a function's RETURN type - so ownership of an over-aligned allocation can cross a call in either direction without losing the alignment it must be freed with.

**Assigning to a `unique` field frees whatever it held.** There is no need to delete first, and no way to leak the old value:

```c
Tree t = default;
t._root = new Node();     // field was null: nothing to free
t._root = new Node();     // frees the FIRST node, then stores the new one
t._root = nullptr;        // frees it early - the release idiom
```

**Rules the compiler enforces:**

| Rule | Why |
|---|---|
| `delete _root;` is **rejected** | The synthesized destructor already deletes it - an explicit delete is a double-free. Assign `nullptr` instead; it frees the pointee. |
| Storing a **borrowed** parameter is **rejected** | The caller still owns it and frees it on scope exit, so the field would dangle. Declare the parameter `move` to transfer ownership. |
| A struct with a `unique` field has **no memberwise copy** | Copying would hand one pointer to two owners. Like `unique_ptr`, it is move-only: `move` it, or write your own `copy()` that clones the pointee. |
| A local aliasing a `unique` field cannot be `delete`d or `move`d | The alias does not null the field, so the field's destructor would still free the pointee. Use `move t._root` to move the **field** itself, which nulls it. |
| **Recursive** ownership is **rejected** | A `unique` field whose pointee type reaches a `unique` field of the same type (a tree or a linked list) would recurse without bound on teardown. There is no good general answer - the recursive teardown overflows on a degenerate shape, and an iterative one needs an allocation during destruction that can itself fail. A recursive data structure knows the shape of its own data, so its author writes the destructor. |

**Taking ownership back out** of a `unique` field is what `move` is for - it nulls the field, so the destructor skips it:

```c
Node* n = move t._root;   // t._root is now nullptr; you own n
delete n;                 // your responsibility
```

**The synthesized destructor also covers a `unique` field that is a fixed array, or one made `unique` only through a generic type argument** - not just a directly-written scalar `unique` field. A `unique Node* kids[8];` field frees each live element in turn, and a field whose type becomes owning only via substitution (`Holder<unique C*> h;`, where `struct Holder<T> { T _v; }`) is released the same way. Every such delete is null-checked, so slots left null - or nulled by an earlier `move` - are skipped.

`unique` is a soft keyword (text-matched at parse time), so identifiers named `unique` still work in other contexts.

#### Local ownership

A `unique` local is an **owning location**, exactly like a `unique` field: it must be
initialized from `new`, a `move` expression, a call that returns `move T*`, or `nullptr`.
Initializing it from a borrowed source is rejected - a borrowed value already has an
owner, and a second owning handle to the same pointer is a double-free waiting to happen:

```c
struct Resource { int id = 0; ~Resource() {} };

void takes(Resource* borrowed)
{
    unique Resource* u = borrowed;   // error: cannot initialize unique 'u' from a
                                      // borrowed value - the source still owns it;
                                      // use 'new', a 'move' expression, or a
                                      // move-returning call, or drop 'unique'
}

{
    unique Resource* a = new Resource();   // OK: freed once at scope exit
}
```

**Reading a `unique` local without `move` yields a borrow**, not a transfer - the
declared type stays unique, the storage stays owned by `a`, and there is no
double-free:

```c
unique Resource* b = new Resource();
Resource* view = b;        // borrow: `b` still owns the Resource
printf("%d\n", view->id);
// b is freed once at scope exit
```

`delete` on a `unique` local is rejected, the same as on a `unique` field - assign
`nullptr` to free it early, or let scope exit free it.

**After an explicit `move` of a `unique T*` local, the source is safe to read again** - it
observes a zeroed pointer that compares equal to `nullptr` - but *dereferencing* it (a
method call, `->`, or field access) is caught at compile time as
`dereference of moved variable '<name>'`, not left to fault at run time:

```c
unique Resource* e = new Resource();
Resource* taken = move e;   // e is now null, but still a legal read
if (e == nullptr) { ... }   // OK: reading e is fine
e->id;                       // error: dereference of moved variable 'e'
```

This use-after-move check is a whole-function dataflow analysis, not a single linear pass
over the text, so it also catches a value read on the *next* iteration of a loop after being
moved inside the loop body - not just a use later in the same straight-line block:

```c
while (cond)
{
    consume(move r);   // r is nulled here
    // ... r read again before being reassigned -> compile error, even though the read and
    //     the move are on different iterations of the loop
}
```

Non-pointer, non-interface value types (structs without the thin-pointer contract, `string`,
etc.) are stricter: any read of a moved-from local, not just a dereference, is rejected as
`use of moved variable '<name>'`. Global and `static` storage is the one place a plain read
after `move` is well-defined instead - see
[Ownership at Global and `static` Scope](#ownership-at-global-and-static-scope).

#### Parameter ownership

A `unique`-typed parameter is exactly a synthesized `move` parameter - the two
spellings are defined to be equivalent, so they cannot drift apart. The callee's
signature is what declares the ownership sink; the call site is unchanged (no
call-site `move`), and the caller's variable is nulled after the call:

```c
void sink(unique Resource* r) { /* r is owned here; freed on return unless moved out */ }
void borrow(Resource* r)      { /* caller still owns r */ }

unique Resource* c = new Resource();
sink(c);      // transfers ownership; c is nulled after the call

unique Resource* d = new Resource();
borrow(d);    // plain-pointer parameter: this is a BORROW, not a transfer - d still
              // owns it and frees it once at scope exit
```

Passing a `unique` value to a plain (non-`move`, non-`unique`) parameter is always a
borrow - you cannot hand ownership to something that did not ask for it.

#### `unique` interface values

`unique` on an interface-typed local or parameter follows the same owning-location
rule, with one extra restriction: boxing into a `unique` interface only accepts a
**heap** source. Boxing a stack value would require a silent heap-promotion, which the
compiler refuses to do implicitly:

```c
interface IShape { int area(); };
class Circle : IShape { int r = 0; int area() { return r * r; } ~Circle() {} };

unique IShape s = new Circle();   // OK: heap source

Circle t;
unique IShape bad = t;            // error: cannot initialize unique 'bad' from a
                                   // borrowed value - ... (t is a stack value)
```

Deleting a `unique IShape` dispatches the concrete implementor's destructor through the
vtable, then frees the object - exactly like `delete` on a scalar interface value today.

Moving a `unique IShape` local follows the same read/dereference split documented for
`unique T*` in [Local ownership](#local-ownership): after `move`, the source is a legal read
that observes a null interface value (both the vtable and data slots are zeroed, so it
compares equal to `nullptr`), but calling a method or accessing a field through it is caught
at compile time as `dereference of moved variable`, not deferred to a runtime crash.

#### `unique` containers

A container's element type is itself a type argument, so `unique` there follows the
same rule as everywhere else: it marks the element position as an owning slot. A
`list<T*>` or `list<IShape>` with a **bare** element type is a **borrowed view** - it
never frees its elements, no matter how they were added. Mark the element type
`unique` to make the list own them:

```c
import "list.cb";

struct Payload { int v = 0; ~Payload() {} };

list<unique Payload*> owner;         // OWNS its elements
owner.add(new Payload());
owner.add(new Payload());
// owner's destructor deletes every element it still holds

list<Payload*> view;                 // BORROWS - never frees
view.add(new Payload());             // caller (or nobody) is still responsible for freeing
```

`list<unique T*>` and `list<T*>` (likewise `list<unique IShape>` and `list<IShape>`)
are **distinct instantiations** with no implicit conversion between them - a function
that takes one does not accept the other.

Container access mirrors the local/parameter rules:

- `[]` / `get(i)` return a **borrow** (`alias`) - reading an element never transfers it out.
- `removeAt(i)` drops the entry; on an owning list it frees the element. There is no
  extraction verb: `get(i)` already hands back the element, and transferring ownership out
  of a container is a deliberately undesigned operation.
- `set(i, move value)` destructs the old owning element (if any) before storing the new one.
- `l[i] = value` stores the element. On a `list<T*>` or a `dictionary<K, T*>` of bare pointers it is the call
  `l.set(i, value)`, so `set`'s ownership rules apply; it is a statement and has no value of its own.
- `insert(i, value)` / `insert(i, move value)` shift `[i, count)` up one slot and store;
  `i == count()` appends. The shift is a raw slot move, so an owning element is neither
  copied nor destructed by it.
- `removeAt(i)` / `clear()` / the destructor free every owning element they discard.
- `.copy()` on a `unique`-element list is a **compile error**: "cannot copy a list of
  unique elements; use move or copy elements explicitly" - a bitwise copy of an owning
  element would hand one pointee to two owners. Bare-pointer lists are unaffected:
  `.copy()` on a borrowed view produces another (correctly) aliasing shallow copy.

> **Breaking change.** Before `unique` existed in this position, a bare `list<T*>` /
> `list<IShape>` owned its pointer/interface elements by default. That is no longer
> true: a bare element type is now always a borrowed view. Code that relied on the old
> owning-by-default behavior must add `unique` to the element type
> (`list<T*>` -> `list<unique T*>`) or it will silently stop freeing its elements.
>
> All standard containers now follow this rule uniformly. `list`, `array`, `dictionary`,
> `hashset`, `btree`, `queue`, and `stack` have all been migrated to borrow-by-default: a
> bare pointer or interface element (or dictionary value) is a borrowed view the container
> never frees, and you mark the element type `unique` to make the container own it. Keys in
> keyed containers stay borrowed regardless - a key is read for comparison on every lookup,
> so it can never be an owning slot.

**An owning local needs `move` to enter a borrowed container.** A borrowed view frees
nothing, so an element it was handed by a *live owning local* dangles the moment that
local goes out of scope. Because the caller - not the container - carries the ownership
policy here, the compiler rejects the borrow at the storing call (`add`, `set`, `insert`,
`dictionary.set`, `queue.enqueue`, `stack.push`) and names the two remedies:

```c
list<Payload*> view;               // borrowed - never frees
Payload* p = new Payload();
view.add(p);                       // ERROR: 'p' still owns it and frees it at scope exit
view.add(move p);                  // OK: p is nulled, the element is the only handle left
view.add(new Payload());           // OK: an rvalue has no other handle either

unique Payload* owned = new Payload();
view.add(owned);                   // OK: `unique` DECLARES an owner elsewhere - a real borrow
```

The rule proves what it rejects: only a live owning *named local of this frame* is
refused. A borrowed parameter, a `get()` / `[]` result, a field, a global, an already-moved
local, an rvalue, and a `unique`-declared owner are all accepted, and `list<unique T*>` /
`list<alias T*>` keep their own element policies. One shape it deliberately does not
catch: passing the local to a helper first (`bag.put(p)`), where the add sees a borrowed
parameter and the object still dies with the caller's local.

#### `[immovable]` structs

`[immovable]` declares that a value of the type may never be moved. Every operation that
transfers a value of the type is a compile error at the operation: `move x`, a by-value return,
a by-value or `move` parameter, `a = b` / `a = move b`, and `T b = a;` (copy or move into a new
owner). A struct with a by-value field of an immovable type (including a fixed-array element) is
immovable too; a pointer field does not propagate. A C++ class whose move AND copy constructors
are both deleted behaves the same way.

Construction in place (`T n = { x = 1 };`, `T n = default;`), pointers, `alias T`, member access
through a pointer or alias, passing `&n`, `new T` and `sizeof` stay legal. `is_movable(T)` is a
compile-time intrinsic that returns 0 for an immovable type and 1 otherwise:

```c
[immovable] struct Pin { int x = 0; };
Pin n = { x = 1 };
Pin* p = &n;          // legal: a pointer borrows
alias Pin q = n;      // legal: an alias borrows
Pin m = n;            // error: 'n' is [immovable], its value may not be copied or moved
```

#### `is_unique(T)` and `compile_error`

`is_unique(T)` is a compile-time intrinsic, the `unique` counterpart to `is_pointer(T)`:
inside a generic instantiation it returns 1 if `T` resolves to a `unique`-qualified
pointer or interface type, 0 otherwise. Like the other `is_*` intrinsics it is only
meaningful inside `if const`:

```c
if const (is_unique(T))
{
    // T is `unique X*` or `unique IShape` in this instantiation - this branch owns
}
```

`is_copyable(T)` reports whether the current generic element type can be copied. `is_cpp_class(T)`
reports whether it is an imported C++ class value. These can distinguish a CFlat move-only value
from a non-copyable C++ class when an operation is constrained by the C++ class ABI, while keeping
the CFlat value operation available:

```c
if const (is_cpp_class(T) && !is_copyable(T))
{
    // T is an imported C++ class whose copy constructor is unavailable
}
```

`is_assignable(T)` is false when `T` is a CFlat struct holding a `const` field anywhere in its
by-value layout (such a value can be constructed but never reassigned), or an imported C++ class
whose same-class assignment clang refuses from both an lvalue and an rvalue, true otherwise. Core
containers relocate with `construct_at`, and only guard in-place reassignment (`list<T>.sort()`,
`channel<T>` / `spsc_queue<T>` slot writes, `view<T>.set()`) with it.

`compile_error("message")` is a builtin usable inside `if const` in generic code. It
marks the enclosing method as poisoned for that instantiation; the error only fires if
the method is actually called (not merely instantiated), which is what lets
`list<unique T*>.copy()` exist in source without breaking every unique-list
instantiation that never calls `.copy()`.

#### `construct_at(T* slot, value)`

`construct_at` initializes one raw, uninitialized slot. An lvalue value is copy-constructed;
`move value` and prvalues are move-constructed. The builtin is for raw storage only; `=` always
assigns to an already-live object. `construct_at` is reserved and cannot be redeclared.
Plain assignment is not a substitute: `h[1].name = h[0].name` releases the old value of `h[1].name` first, so on raw `malloc` memory it
releases garbage.

### File-Scope Global Initializers

A file-scope global initializer that folds at compile time (literals, constant arithmetic, `const`
integers, the address of another global) is a constant. One that does not fold is a **dynamic
initializer**: the global is zero-filled, then assigned once before `main` runs (`main()`,
`main(int, char**)`, and `--run`). Dynamic initializers run in declaration order, C++ class globals
taking their turn among them, and an imported file's globals run before its importer's, so a diamond
import runs the shared file once. Scalars, pointers to any type, CFlat structs without a destructor,
and by-value imported C++ class globals (`RvR gr = &ga;`, `RvI gi = 5;`, `std.function<int(int)> gf = f;`,
`std.string s = "abc";`, a brace list `T g{1, 2};`) are in scope, and so are owning CFlat values (`string`,
`unique T*`, `unique<T>`, a struct with a destructor), built from a call, `new`, a constructor, a concatenation or a
brace list. The initializer converts, refuses and
constructs in place exactly as the same declaration in a function body does, so a C++ object is built
once, at its own address, before `main`. A temporary that a brace list binds to a reference member of the
global, at any depth, lives as long as the program when the member refers to a number, an enum, a
pointer or a function pointer (`{x}` there is `x`); it takes the referent's type, and a mutable reference
takes only a global of that type. A reference member to a class or an array takes only a global object,
so a braced list, a converting value (`"abc"` for `const std::string&`) and a pointer of another pointee
(other than to `void*`) are refused. An omitted reference member takes its default initializer, which is
refused only when it binds a temporary (`const int& r = 5`). Two shapes a local
accepts are also refused at file scope:
a brace list on an `std.initializer_list` (or on a C++ aggregate holding one), whose backing array would
die with the startup frame; and a brace list on a `thread_local` or `extern` C++ class global. A global of an owning type holds the value until `move g` empties it (it may then be
reassigned); reading without `move` borrows, and an implicit consume of a borrowed owner is refused. A fixed array of
owning elements takes a positional list of run-time values, as the local would. An interface, a closure or a
function-typed global, and a view keep the constant-only rule, and so does a fixed array of non-owning scalars with a
non-constant element. A CFlat struct's brace list (named fields, nested lists, a fixed array of such structs, of any
dimension) is built as the same list on a local: a list of constants folds to a constant global, also with a fixed
array field, an enumerator, a union member or a nested list. A struct field that is an array of structs given
named elements (`P[2] ps` in `{ ps = { {a = 1}, {b = 5} } }`) stays a run-time value, as does a list that calls a
user function; a run-time value runs before `main`. A user-written no-argument constructor whose body reads memory
(assigning a field counts) is never folded: a brace list of that struct, or of an array of it, runs before `main`
(a `thread_local` one is refused), and a global of it with no list or `= default` is refused.
A dynamic global is not a compile-time constant: `if const`, an array bound and a value argument
refuse it. A direct reference to a later-declared global is still an error, and an initializer cannot
name its own global. Inside a namespace a member hides an outer name from its declaration on; above
it, the outer name is what an initializer reads. Nothing is destroyed at exit.

### Ownership at Global and `static` Scope

Storage whose lifetime outlives the frame - a file-scope global, or a `static` local -
follows three rules. They exist because such storage is entered more than once and its
lifetime cannot be proven, so the frame-local rules do not carry over unchanged.

**1. Owning types are legal there.** A `unique T*` global, or a global of a struct with
owning fields or a destructor, is allowed. Reading one without `move` yields a borrow,
exactly as it does for a local:

```c
struct Resource { int id = 0; ~Resource() {} };

unique Resource* gOwner = nullptr;

void setup()
{
    gOwner = new Resource();
    Resource* view = gOwner;    // borrow: the global still owns it
    printf("%d\n", view->id);
}
```

**2. An implicit consume out of that storage is an error.** A plain `=`, a by-value
return, or a field default that would TRANSFER the value silently empties storage the
next entry still reads, so it is rejected. Write `move` to say so, or give the type a
`copy()` method. A brace field (`{.f = g}`) follows `T x = g;`: it copies what that copies
and refuses the rest. A raw pointer field only borrows:

```c
struct Box { unique Resource* item = nullptr; };
Box gBox;

Box takeIt()
{
    Box o;
    o = gBox;            // error: cannot consume owning value 'gBox' out of storage that
                         // outlives this function ... Write 'move gBox' to take the value
                         // and re-initialize the storage, or give 'Box' a 'copy()' method
    return o;
}

Box moveIt() { Box o = move gBox; return o; }   // OK: transfers AND re-initializes gBox
```

Returning an owning **field** of a global is the same consume, and is rejected the same way
(`return gWrap.b;`). Returning a whole global, a `static` field or a `static` local by value
copies it when the type is copyable (`string`, `list`, a dictionary, a struct of those, a
closure): the caller gets the copy `T x = g;` makes, and the storage keeps its value. A type
that cannot be copied (a struct with a `unique` field, a `stringbuilder`, a `channel`, a list
of `unique` pointers, a `move` interface value) is refused with the same error as above.
`return move g;` takes the value and re-initializes the storage. An `alias R` return type
hands out a borrow instead and transfers nothing.
A `move` interface return hands the object to the caller, so a plain `IV` or `unique` global,
`static` field or `static` local is refused there too, in any `?:` arm: write `return move last;`.
This includes an assignment returned by value (`return last = new K(n);`): assign, then move.

The declaration-init spelling (`Box o = gBox;`) is rejected by the same rule as assignment,
return-of-field, and field-default consumes.

**`move` out of such storage RE-INITIALIZES it**, so re-entry is defined rather than
reading a moved-from husk: the second `move gBox` yields an empty `Box`, and a
`move` of a global `string` yields `""`. This is the equivalent of Rust's
`Option::take()`.

A field default naming a global is the sharpest case, since it is written once but runs
on every construction of the type - so a consuming one would be silently one-shot:

```c
Box seed;
struct Wrap { Box[2] arr = { seed }; };   // error unless Box is copyable
```

**3. Nothing at global or `static` scope is destructed at program exit.** No teardown is
synthesized for such storage; an owning global still holding a value when the program ends
simply leaks, and the OS reclaims it. This matches Rust, where `static` items are never
dropped. For deterministic cleanup, move the value into a local and let normal scope exit
destruct it, or discard it explicitly:

```c
{
    unique Resource* owned = move gOwner;   // gOwner is re-initialized to nullptr
}                                           // freed here, at scope exit

_ = move gBox;                              // explicit release, in place
```

Destructors on non-global values are unaffected: a `mutex` field inside a struct that dies
during the run still runs `~mutex()` as always. Only the global/`static` storage class
opts out.

### Memory Deallocation (`delete`)

Four delete forms cover the different deallocation scenarios:

| Form | When to use |
|------|-------------|
| `delete ptr` | Free a single object allocated with `new T` or `new T(...)`. Calls the destructor if one is defined. |
| `delete[] ptr` | Free a primitive array allocated with `new T[n]` where `T` has no destructor. Does NOT call destructors. |
| `delete[n] ptr` | Free a struct/class array of `n` elements. Calls the destructor on each element in order, then frees the buffer. |
| `delete[_] ptr` | Free a raw buffer without calling any destructors. Use this for arrays of primitives when `delete[]` would be ambiguous, or to free just the backing storage of a container. |

```c
// Single object
MyStruct* s = new MyStruct;
delete s;                     // calls ~MyStruct() if defined

// Primitive arrays
i8* buf = new i8[1024];
delete[] buf;                 // or: delete[_] buf  (equivalent for primitives)

// Struct arrays - must supply the count
Widget* ws = new Widget[n];
delete[n] ws;                 // calls ~Widget() n times, then frees

// Raw buffer of a struct array - no destructors
Widget* raw = new Widget[n];
delete[_] raw;                // frees memory only, no destructor calls
```

`delete[]` is rejected for struct types - the compiler requires you to choose
explicitly between `delete[n]` (with destructors) and `delete[_]` (without).
`delete[0]` is also rejected; use `delete[_]` to free a zero-or-unknown-count buffer.

> **Owning containers copy = double-free.** `list<T>`, `dictionary<K,V>`, and similar
> containers own their backing buffers. Assigning one by value (e.g. field assignment)
> shallow-copies the header but shares the buffer. Both copies then free the same
> memory at scope exit - heap corruption. Pass containers by pointer or use `move` to
> transfer ownership.
>
> ```c
> list<int> a; a.add(1);
> list<int> b = a;   // WRONG: b and a share the backing buffer -> double-free
> ```
>
> `string` is different: `list<string>::add` and `dictionary::set` take `move string`
> and deep-copy a borrowed (non-owning) argument, so strings stored in containers are
> safe. A plain `string s2 = s1;` assignment also shares the buffer - own an
> independent copy with `s1.copy()`.
>
> For `list<unique T*>` / `list<unique IShape>` specifically, `.copy()` is not merely
> unsafe - it is a **compile error** ("cannot copy a list of unique elements; use move
> or copy elements explicitly"), because a bitwise copy of a `unique` element would
> hand one pointee to two owners. Bare (borrowed) `list<T*>` still allows `.copy()`,
> and it is correct there: two lists of non-owning references aliasing the same objects
> is exactly what "borrowed" means. See [`unique` Ownership](#unique-ownership).

### Discarding a Result (`_`)

`_` is the discard target. `_ = expr;` evaluates the right-hand side for its side effects and
throws the value away. It works for any result type, and if the value is an owning temporary
(an owning struct, `string`, or closure) it is destructed at the end of the full expression -
so discarding never leaks:

```c
_ = compute();        // ignore a return value
_ = makeToken();      // owning struct: built, then freed at the end of this statement
```

A bare call statement behaves the same way - `makeToken();` on its own also frees its result -
so `_ =` is mostly about signalling intent ("I am deliberately ignoring this").

`_` is reserved: it cannot name a variable, and only the plain `=` form is allowed (`_ += x` is
an error). It is also the wildcard in tuple destructuring (see
[Destructuring Declaration](#destructuring-declaration)) and in `switch` arms (`case _ =>`).

---


## Namespaces & Modules

### Namespaces

```c
namespace MathUtils
{
    int add(int a, int b)      { return a + b; }
    int multiply(int a, int b) { return a * b; }

    namespace Advanced
    {
        int square(int x) { return x * x; }
        int cube(int x)   { return x * x * x; }
    }
}

MathUtils.add(3, 4);             // 7
MathUtils.Advanced.square(4);    // 16
```

A dotted name declares the nested chain in one line - `namespace os.windows { ... }`
is equivalent to `namespace os { namespace windows { ... } }`.

Namespaces can also hold `extern` declarations. The function registers under its
qualified lookup name but keeps its bare linkage symbol, so the namespace isolates
the *name*, not the import: core's `os.windows.Sleep` and a header-imported bare
`Sleep` bind to the same Win32 function.

```c
namespace os.windows
{
    extern stdcall void Sleep(i32 ms);   // links against "Sleep"
}

os.windows.Sleep(10);   // qualified lookup, bare linkage
```

Namespaces can also hold global variables (including `const`). They are scoped to
the namespace: access them as `Namespace.name` from outside, or by the bare name
from inside the namespace (a nested namespace sees its parents' globals). The bare
name is not visible outside the namespace, and two namespaces can each declare a
global of the same name without colliding.

```c
namespace Cfg
{
    int counter = 0;
    const int WIDTH = 120;

    void bump() { counter++; }   // bare sibling access inside
}

int w = Cfg.WIDTH;   // 120 - qualified access from outside
Cfg.counter = 5;     // qualified write
int c = counter;     // error: 'counter' is not visible outside Cfg
int x = Cfg.HEIGHT;  // error: 'HEIGHT' is not a member of namespace 'Cfg'
```

### `using` Aliases

```c
using Math    = MathUtils;           // global alias
using MathAdv = MathUtils.Advanced;  // alias to nested namespace

Math.add(3, 4);    // 7
MathAdv.square(5); // 25

void myFunc()
{
    using M = MathUtils;   // local alias, only visible inside this function
    M.multiply(2, 3);      // 6
}
```

An alias may also name a type form, not just a namespace - a generic instantiation, a pointer,
or a fixed array:

```c
using IntList = list<int>;   // generic instantiation - IntList xs; xs.add(1);
using Handle  = void*;       // pointer alias - lowers to i8*
using Vec3    = float[3];    // fixed-array alias - Vec3 v = default; v[0] = 1.0f;
```

It may also name a **function (callback) type** - either a thin `function<R(Args)>` or a fat
`Lambda<R(Args)>` (see [Function Pointers](#function-pointers)). The alias is usable everywhere the
spelled-out type is: a parameter, a local, a struct field, or a return type. For a `Lambda<...>`
alias, ownership of any captured state flows through it unchanged.

```c
using WaitCallback  = function<void(void*, bool)>;  // thin: a WAITORTIMERCALLBACK (C ABI) shape
using EventCallback = Lambda<void(void*)>;            // fat: an event/handler that may capture
using IntUnaryOp    = Lambda<int(int)>;               // fat: makeAdder below captures `base`

struct Button { EventCallback onClick = default; }  // alias as a field type

int apply(IntUnaryOp f, int x) { return f(x); }     // alias as a parameter type
IntUnaryOp makeAdder(int base)                      // alias as a return type
{
    IntUnaryOp f = (int x) => x + base;             // captures base -> must be a Lambda<...>
    return f;
}
```

The `*` / `[N]` suffix is part of the alias and is folded onto the use site: `using PP = int*;`
then `PP* x;` yields `int**` (two pointer levels are the maximum; three is an error). A pointer
to an aliased fixed array (`Vec3* p`) is rejected like a written `float[3]*`.

A structured RHS (generic, pointer, or array) must resolve to a known type or the compiler
errors. A bare-identifier RHS that does not name a known type is treated as a namespace alias
(as in the first example) - so a namespace can be aliased before it is defined.

Aliases can also be declared in a struct or class body. They are visible throughout that body,
including fields and methods, and are resolved separately for each generic instantiation:

```c
struct Box<T>
{
    if const (is_interface(T)) { using P = T; }
    else { using P = T*; }
    P value = default;
    P get() { return value; }
};
```

Function-scope aliases end at the closing brace of the function.

### Module Imports

Split code across multiple files with `import`:

```c
import "list.cb";
import "dictionary.cb";
```

Imported functions, structs, and namespaces are available immediately after the import.

#### Grouped imports (`{ ... }`)

A brace-wrapped comma list imports several files on one line - a shorthand for writing the
same plain `import "x";` statements separately:

```c
import { "list.cb", "dictionary.cb" };
import { "sqlite3.h", "sqlite3.c" };   // binds the header, compiles the .c (see C Interop)
```

A `.cb` or `.c` entry routes exactly like a bare `import "x";` (the dispatch is per entry), so a
group can mix CFlat sources and C inputs. A trailing comma is allowed.

The **C-header entries of a group share one translation unit**: the extraction stub `#include`s
each header in listed order, so an earlier entry satisfies a later one's prerequisites. This is
how you bind a header that is not self-contained on its own - e.g. `tlhelp32.h` needs
`windows.h` included first:

```c
import { "windows.h", "tlhelp32.h" } lib { "user32.lib", "gdi32.lib" };
```

cflat has no built-in knowledge of any specific header; the dependency lives entirely in your
source. (A bare `import "tlhelp32.h";` fails with a diagnostic suggesting this grouped form.)
Each header still registers only the decls in its own directory, so the group does not
over-expose. See [C Interop](C_INTEROP.md) for details.

Group-level `lib` and `define` clauses apply to the **whole group**:

```c
import { "windows.h", "shlwapi.h" } lib "shlwapi.lib";
```

Every header import is disk-cached (see [Caching](CACHING.md)); a group's header entries are
folded into one cache key together. An `as` alias is meaningful only
when the group holds a single filename, since one alias cannot name several files; use separate
`import` lines when you need an alias or a per-entry `lib` / `define`.

#### C++ imports (`import cpp`)

Use `import cpp` when a file or header must be bound as C++; the filename extension is irrelevant:

```c
import cpp "vendor/widget.h" lib "widget.lib" define "WIDGET_USE=1";
import cpp { "vendor/widget.h", "vector", "string" };
```

A single-file C++ import accepts `lib`, `framework`, and repeated `define` clauses.
A grouped C++ import accepts the same clauses at group level; `as` is only for one filename, and
package-only `from` / `pri` clauses are not valid. A grouped import is one C++ translation unit:
its headers share one header set and one cache key. Every import is disk-cached, so a warm
compile does not reparse the headers.

**Prefer one grouped `import cpp` over many single lines.** Each `import cpp` line is its own clang
translation unit, and each one parses its own copy of every system header it reaches (`<vector>`,
`<string>`, ...). Ten single-line imports of headers that all include `<string>` parse `<string>` ten
times and keep ten copies in memory, and a C++ question the cache has not answered yet (a new call or
operator in edited code) can be tried in every one of them. One group parses the shared headers once:

```c
// Preferred: one translation unit for headers used together.
import cpp { "geo/point.h", "geo/shape.h", "geo/render.h", "vector", "string" };

// Avoid: three translation units, three copies of <vector> / <string>.
import cpp "geo/point.h";
import cpp "geo/shape.h";
import cpp "geo/render.h";
```

Within a group the headers see each other in listed order, as `#include` lines in one C++ file do. Keep
a header on its own line only when it must not see the others: it redefines a name another header also
defines, its macros would change another header, or its meaning depends on not seeing an earlier header.

Raw-pointer parameters of imported C++ functions borrow by default. To transfer a CFlat owner to
a C++ callee that takes ownership, write `move p`; this consumes `p`, and later use is rejected.

CFlat `new` / `delete` (the active allocator) and C++ `new` / `delete` (global `operator new`) are two
allocator families. For scalars and CFlat types they must not be mixed: a block from one family freed
by the other is undefined behaviour, with no diagnostic (like `malloc` vs `new` in C++). Imported C++
class types already pair their own `new` and `delete`.

#### Import alias (`as`)

Give an imported file a local alias so its symbols are accessible under a qualified name:

```c
import "ns_math.cb" as Math;

int s = Math.square(5);   // calls square() from ns_math.cb
Math.Point p;             // uses Point struct from ns_math.cb
```

`import "file.cb" as Alias` is a caller-side alias, not a namespace boundary. The file's symbols are compiled as-is (unqualified names in the file continue to work), and `Alias.X` resolves to `X` only if `X` was declared in that file. Accessing a name not contributed by the file is a compile error.

If two imported files both declare a symbol with the same name and signature, that is a collision - the author should put the conflicting declarations inside a `namespace` block to make them distinct.

#### macOS frameworks (`import framework`)

On a macOS (Darwin) target, `import framework` links an Apple framework as a Mach-O load
command, so its symbols become plain externs instead of runtime `dlopen`/`dlsym` lookups:

```c
import framework "AppKit";                     // single framework
import framework { "AppKit", "Foundation" };   // several on one line
```

To bind a framework's C headers (auto-extern the declarations) AND link it, add a `framework`
clause to a header/package import:

```c
import package "CoreGraphics/CoreGraphics.h" framework "CoreGraphics";
```

Linking is **SDK-free after a one-time `cflat --init`**: the harvest writes tbd stubs for
AppKit / Foundation / CoreFoundation (plus `libobjc`) under `~/.cflat/macsdk`, and the bundled
`ld64.lld` resolves the frameworks from there - no Xcode or Command Line Tools needed. Header
**binding** (the `framework` clause on a header import) still needs a real SDK (`$SDKROOT` or
`xcrun`) because the harvested stubs carry no headers. Objective-C frameworks such as AppKit are
driven through the objc runtime (see `core/cocoa.cb`), which links AppKit + Foundation this way
and obtains `objc_msgSend` via `dlsym(RTLD_DEFAULT, ...)`. Targeting a non-macOS platform with
`import framework` is a compile error. See [C Interop](C_INTEROP.md) and the `--framework` flag
in [CLI](CLI.md).

#### Deploying a package resource (`pri` clause on `package-nuget`)

A `pri "<file>"` clause on an `import package-nuget` line locates the named `.pri` inside the
resolved NuGet package and copies it next to the output exe as `<exe>.pri` (WinUI's MRT probes
`resources.pri` and `<exe>.pri` beside an unpackaged exe). It is only valid on `package-nuget`
imports and deploys only when emitting a native exe:

```c
import package-nuget "Microsoft.UI.Xaml.winmd" from "Microsoft.WindowsAppSDK.WinUI/1.8.260224000" pri "Microsoft.UI.Xaml.Controls.pri";
```

---

## Type Casting

C-style casts truncate or sign-extend between numeric types:

```c
float f = 3.9f;
int   i = (int)f;    // 3  (truncate toward zero)

i32 neg32 = -1;
i64 big   = (i64)neg32;   // sign-extended to -1

i64 big64 = 0x200000005;
i32 trunc = (i32)big64;   // 5  (low 32 bits)
```

### `bool` in arithmetic

`bool` is an `i1`. The comparison operators (`==`, `!=`, `<`, `<=`, `>`, `>=`)
and the logical operators (`&&`, `||`, `!`) yield a normalized `bool` - exactly
`0` (false) or `1` (true), never a wider unspecified value. A `bool` widens to an
integer as that same `0`/`1` (a `zext i1`), both implicitly in arithmetic and via
an explicit `(int)` cast - the two forms emit identical IR, so the cast is
optional:

```c
int j = 0;
j = j + (a >= b);        // +1 when a >= b, +0 otherwise (no cast needed)
j = j + (int)(a >= b);   // identical: redundant cast

bool flag = (a >= b);
int  x = flag;           // x is 0 or 1
```

Because the result is guaranteed `0`/`1`, summing comparisons is well-defined -
the basis for branchless code such as counting how many sorted keys are `<= key`:
`j += (key >= keys[k])` over the run gives the exact rank with no data-dependent
branch.

UFCS integer narrowing methods - each wraps to the target width:

```c
i32 v = 128;
i8  b = v.to_i8();    // -128 (wraps)
v.to_i16();           // 128
v.to_i32();           // 128
v.to_i64();           // 128
```

Float UFCS methods:

```c
(3.7f).floor();    // 3.0
(-3.7f).ceil();    // -3.0
(3.5f).round();    // 4.0
(-5.5f).abs();     // 5.5
(9.0f).sqrt();     // 3.0
```

### Integer <-> pointer casts

A C-style cast moves freely between any integer type, any pointer type, and across
the two. This is essential for C interop, where the Win32 `LPARAM` / `WPARAM` /
`HANDLE` / `HMENU` types are passed as integers that actually carry pointers or
opaque handles:

```c
i64 lParam = ...;
Node* p   = (Node*)lParam;     // integer -> pointer
i64   back = (i64)p;           // pointer -> integer
void* h    = (void*)(i64)id;   // small integer widened, then -> pointer
Foo*  f    = (Bar*)b;          // pointer -> pointer (reinterpret, no runtime cost)
```

| Conversion | Allowed | Behavior |
|------------|---------|----------|
| integer -> pointer | explicit cast | the integer is extended by its signedness, then its bits become the address |
| pointer -> integer | explicit cast | the address becomes an integer; **truncated** if the target integer is narrower than a pointer |
| pointer -> pointer | explicit cast | pure reinterpret, zero runtime cost |
| literal `0` -> pointer | **implicit** | yields a null pointer (this is what `= default` / null-init does) |

Only the integer literal `0` converts to a pointer implicitly (the null case).
Every other integer<->pointer move requires the explicit cast - there is no
implicit conversion of a general integer to a pointer or back.

**Round-trip handles and addresses through a 64-bit integer, never `i32`.** On the
x64 target a pointer is 64 bits, so `(i32)somePointer` silently drops the top half
of a real handle. Use `i64` / `u64`:

```c
HANDLE h = ...;
i64 token = (i64)h;            // safe round-trip
HANDLE h2 = (HANDLE)token;     // recovers the original handle

i32 bad = (i32)h;              // WRONG: truncates a 64-bit handle to 32 bits
```

Likewise, when widening a small integer (an enum value, a control id) into a
pointer slot, cast it to `i64` first - `(void*)(i64)id` - so the value occupies the
full pointer width rather than relying on the narrow integer's extension.

A struct **value** cast to a pointer is rejected (use `&value`; `array<T>.getPtr(i)` is the element pointer of an array); only
integers and other pointers reinterpret to a pointer.

### Unsigned narrow-integer casts: always widen to `int` before use

A cast to an unsigned narrow type like `u8` produces a signed `i8` in LLVM IR.
When you then use the result as an array index or in a comparison, the signed
interpretation means values >= 128 appear negative and index or compare incorrectly.

Always widen to `int` (or another signed integer) after an unsigned narrow cast
before using the value as an index or operand:

```c
i8* data = ...;
int[256] freq;

// WRONG: (u8)data[i] is still i8 in IR; values >= 128 sign-extend to negative
freq[(u8)data[i]]++;         // mis-indexes for bytes >= 128

// CORRECT: widen to int first so the zero-extension is explicit
freq[(int)(u8)data[i]]++;    // correct zero-extension to 0..255
```

The same applies to comparisons and any arithmetic that must treat the byte as
unsigned: `if ((int)(u8)c >= 128)`, `int idx = (int)(u8)src[i];`.

---

## Null-Safety

### Null-Conditional Access (`?.`)

Dereferences a pointer only if it is non-null; short-circuits to zero/null otherwise:

```c
struct Node { int value = 99; };

int readValue(Node* node)
{
    return node?.value;   // 0 if node is null
}
```

The result is a value, so `node?.value = 5` is an error: check the pointer first.

A shared `static` member follows the same rule: `node?.count` is zero when `node` is null.

A field of a C++ class (`node?.items`) is read in place; it is copied only where the value is kept (a
variable, a by-value parameter, `return`). When `node` is null, the reader sees a default-constructed
object that lives to the end of the full expression, so the class needs a default constructor.
The address of the field or of one of its members (`&(node?.items).count`) is `nullptr` in that case.

### Null-Coalescing (`??`)

Provides a fallback when the left side is null (pointers) or zero (integers):

```c
int read(Node* node)
{
    return node?.value ?? -1;   // -1 if node is null
}

int x = 0;
int y = x ?? 42;   // 42  (x is zero, treated as "empty")

const char* name = tryGetName() ?? "Unknown";
```

When `p` is a plain pointer and `make()` returns an owned one, the result of `p ?? make()` is a borrow, and `p`
is never freed. The object that `make()` built is freed:

- at the end of the statement, when the statement only reads or tests the result or passes it to a call that
  does not keep it;
- with the local that receives it (`T* q = p ?? make();`), when that local and its copies are only read.

It is not freed when the pointer, or one read out of the object, goes further: returned, stored in a field, a global,
a container or a longer-lived local, or its address taken. Bind the result of `make()` to a local first in those
cases. A place that takes ownership (a `unique` field or variable, `list<unique T*>.add`, a `move` return) refuses the
join, because it would also free what `p` points to.

### `nullptr`

`nullptr` is the null pointer constant - a pointer that points at nothing. Use it
to initialize, clear, or compare any pointer type. CFlat spells it `nullptr` (not
`null` or `NULL`):

```c
Node* p = nullptr;          // explicit null initializer
p = nullptr;                // clear a pointer

if (p == nullptr) { ... }   // null check
if (p != nullptr) { ... }   // non-null check
```

- A pointer field with no declared initializer is already zero-filled to `nullptr`
  by `= default`, so an explicit `= nullptr` is only needed when you want it stated.
- The integer literal `0` also converts to a null pointer implicitly, but prefer
  `nullptr` for clarity - it documents intent and reads as a pointer, not a number.
- Pass `nullptr` for optional C-interop arguments that expect a pointer
  (`GetModuleHandleA(nullptr)`, a `nullptr` window handle, etc.).
- `nullptr` carries no ownership, so assigning it never triggers a move and is the
  way to break a `view`/`span` bond (see [Ownership](#ownership--lifetime-move-keyword)).

Dereferencing or member-accessing a `nullptr` is undefined at runtime; reach for
the null-safe `?.` operator above when a pointer may legitimately be null.

---

## Type Introspection

### `typeof`

Returns the type name of an expression or type as a `const char*` at compile time:

The printed form uses the source spelling, with aliases folded to their canonical names. For
example, `typeof(array<MyInt>)` prints `array<int>` when `MyInt` aliases `int`.

```c
int  i = 0;
bool b = false;

typeof(i)         // "int"
typeof(b)         // "bool"
typeof(int)       // "int"
typeof(MyStruct)  // "MyStruct"
```

### `nameof`

Returns the name of a variable, field, or type as a `const char*` at compile time:

```c
int myVar = 0;
nameof(myVar)        // "myVar"
nameof(thing.value)  // "value"
nameof(MyStruct)     // "MyStruct"
```

### `sizeof` / `alignof`

```c
sizeof(int)        // size in bytes
alignof(MyStruct)  // alignment in bytes
```

A variable name also works: the operand measures the variable's declared
storage. For a fixed-size array that is the full byte capacity, which is the
common buffer-capacity idiom in C interop:

```c
char[128] buf;
u32 cap = (u32)sizeof(buf);   // 128
int x = 5;
sizeof(x)                     // 4 - same as sizeof(int)
```

On a name collision the type meaning wins, matching C. The result is typed
`i64`.

`countof(array)` returns the outermost element count of a fixed-size array as a
compile-time `i64`; its operand is not evaluated. Pointers, array views, unique
arrays, and non-arrays are rejected. Ordinary name lookup runs first, so a
visible variable or function named `countof` takes precedence over the intrinsic.

`offsetof(Type, field)` returns the byte offset of a record member as `u64`.
Nested value fields use dotted paths; a path cannot pass through a pointer.
Offsets for imported C and C++ records use clang's record layout.

```c
struct Header { char tag = default; double value = default; };
const u64 value_offset = offsetof(Header, value);  // 8
```

---

### `embed("path")`

Folds a file's bytes into the program at compile time, the way C23 `#embed` and
Rust `include_bytes!` do. It is an expression, not a declaration specifier, and
takes exactly one string literal.

```c
const string shader = embed("shaders/blit.glsl");   // string, byte-exact length
const u8[] payload  = embed("data/payload.bin");    // u8[N], N = the file size
u32 n = (u32)sizeof(payload);                       // the asset's byte count
```

- The path resolves against the directory of the **source file that writes the
  call** - not the working directory and not the import path. An absolute path,
  a missing file, or a path that climbs out of that directory with `..` is a
  compile error at the expression, as is a zero-byte file (`u8[0]` is not an
  array, and C23 `#embed` rejects the empty case for the same reason).
- The result type comes from the destination: `string` when the destination is a
  string, `u8[N]` otherwise, with `N` taken from the file - so `sizeof` measures
  the asset. Any other destination type is an error naming both spellings.
- The bytes live in one private read-only constant global (`.rdata` / `.rodata` /
  `__TEXT,__const`) on every target, so `embed` also works under `--run`. A
  file-scope declaration binds that constant directly; a local declaration copies
  it into the frame, so declare large assets at file scope.
- Text needs no NUL suffix: `string` carries its own length, and `0x00` bytes in a
  binary asset survive intact.
- Embedded assets are listed in `<out>.cflat-dep.json`, so editing an asset
  invalidates the up-to-date check and relinks.

v1 takes one literal path: no globs, no directories, no length limit.

---

## Annotations

Annotations are user-defined metadata attached to struct fields, classes, or interfaces. Define an annotation struct with `annotation`, then apply it with `[Name]` or `[Name(args)]`. An annotation must be declared (in the current file or an import) before use; an undeclared annotation is an "Unknown annotation" error. The COM/WinRT `[winrt]` and `[uuid(...)]` markers are ordinary annotations declared in `com.cb`.

```c
annotation Private   { };
annotation JsonName  { string value; };
annotation MaxLength { int value; };

struct Person
{
    [JsonName("full_name")]
    string name = default;

    [Private]
    string _token = default;

    [JsonName("age_years")]
    [MaxLength(50)]
    int age = 0;
};
```

Read annotation values at compile time with `annotationof(StructType, "fieldName", "AnnotationName")`. Returns a `string` - `"1"` for marker annotations, the serialized value for single-field annotations, or empty if the annotation is absent:

```c
string fn  = annotationof(Person, "name",   "JsonName");   // "full_name"
string prv = annotationof(Person, "_token", "Private");    // "1"
string ml  = annotationof(Person, "age",    "MaxLength");  // "50"
string none = annotationof(Person, "age",   "Private");    // ""  (not present)
```

An annotation applied to a class or interface is read with the two-argument form `annotationof(Type, "AnnotationName")`:

```c
[winrt] class Cat : IPurr { ... };

string isWinrt = annotationof(Cat, "winrt");   // "1"  (present)
string none    = annotationof(Cat, "Private"); // ""   (not present)
```

---

## Reflection

Reflection walks a struct's fields at runtime and dispatches to visitor callbacks. Import `interfaces.cb` to get `IReflector`.

### `IReflector` interface

```c
interface IReflector
{
    void visitInt(string name, i64 value);      // widened: a 64-bit field is not truncated
    void visitBool(string name, bool value);
    void visitFloat(string name, double value); // widened: a double field is not narrowed
    void visitString(string name, string value);
    void visitNull(string name);
    void beginObject(string name);
    void endObject();
    void beginArray(string name);
    void endArray();
};
```

### `reflect(value, visitor)`

`reflect` is a compiler intrinsic that iterates every field of a struct and dispatches to the appropriate visitor method. Nested structs recurse with `beginObject`/`endObject`. `list<T>` fields call `beginArray`/`endArray`. Fields marked `[Private]` are skipped:

```c
struct Point { int x = 0; int y = 0; };

// Implement IReflector
class Printer : IReflector
{
    void visitInt(string name, i64 v)    { printf("%s=%lld ", name.data(), v); }
    void visitBool(string name, bool v)  { }
    void visitFloat(string name, double v){ }
    void visitString(string name, string v){ }
    void visitNull(string name)          { }
    void beginObject(string name)        { printf("%s:{", name.data()); }
    void endObject()                     { printf("} "); }
    void beginArray(string name)         { }
    void endArray()                      { }
};

Point p;
p.x = 3;
p.y = 7;

Printer pr;
IReflector visitor = pr;
reflect(p, visitor);    // prints: x=3 y=7
```

`reflect` also works on null pointers - calls `visitNull` with the field name.

### Compile-Time Serialization (`json_const` and `xml_const`)

`json_const(TypeName, { ... })` folds a brace literal at compile time and returns a string
constant containing JSON. The result can be used anywhere a string literal can be used. The
initializer accepts only integer, float, boolean, and string literals, `EnumType.Member`
references, nested named braces, and positional list braces. Struct fields must be named; fields
not included in the literal are omitted. `[JsonName("...")]` changes a key, and `[Private]`
skips a field. Enum members are serialized as their names, as JSON strings.

```c
enum Mode : int { Fast, Safe };
struct Meta { int count = default; };
struct JsonConfig {
    [JsonName("mode_name")] Mode mode = default;
    Meta meta = default;
    list<int> values = default;
};

string json = json_const(JsonConfig, {
    mode = Mode.Fast,
    meta = { count = 3 },
    values = { 1, 2, 3 }
});
// {"mode_name":"Fast","meta":{"count":3},"values":[1,2,3]}
```

`xml_const(TypeName, { ... })` uses the same compile-time literal fold and returns an XML string
constant. The root type is a transparent wrapper: its fields become the top-level elements. Each
output name is the field name or its `[JsonName]` value. A struct field becomes an element, and a
scalar field becomes an attribute. A scalar field marked `[JsonText]` becomes an element whose
text is the scalar value. A `list<struct>` field emits repeated elements with its output name. XML
text and attribute values are escaped automatically.
As with JSON, fields marked `[Private]` are skipped.

For XML, unnamed scalar fields with a declared literal default are still emitted. This is useful
for boilerplate attributes such as `string xmlns = "...";`. An unnamed field initialized with
`default` is omitted. Root fields must be structs or `list<struct>` fields.

```c
enum Dpi : int { Unaware, PerMonitor };
annotation JsonText { };
struct Settings {
    [JsonText] Dpi dpi = default;
    string xmlns = "urn:example:settings";
};
struct Dependency { string name = default; };
struct Assembly {
    string xmlns = "urn:example:assembly";
    list<Dependency> dependency = default;
    Settings settings = default;
};
struct XmlDoc { Assembly assembly = default; };

string xml = xml_const(XmlDoc, { assembly = {
    dependency = { { name = "one" }, { name = "two" } },
    settings = { dpi = Dpi.PerMonitor }
} });
// <assembly xmlns="urn:example:assembly"><dependency name="one"/><dependency name="two"/><settings xmlns="urn:example:settings"><dpi>PerMonitor</dpi></settings></assembly>
```

The common errors are:

- A non-literal value is rejected because the initializer must be a compile-time literal.
- An unknown named field is rejected; the field must exist on `TypeName`.
- An enum value must name a member of that enum, such as `Mode.Fast`.
- Positional initialization of a struct is rejected; use named fields, including in nested braces.

XML also rejects scalar root fields and `list<T>` fields whose elements are not structs. Nested
named brace initializers (`field = { ... }`) are ordinary brace initialization as well; see
[Brace Initializers](#brace-initializers).

---

## Range-Based For

Iterate over any type that provides `count()` and `get(int)` methods (including `list<T>`, `array<T>`), over an imported C++ class with callable `begin()` and `end()`, or directly over C-style fixed arrays:

```c
import "list.cb";

list<int> nums;
nums.add(10);
nums.add(20);
nums.add(30);

for (int x in nums)
    printf("%d\n", x);
```

C-style fixed arrays work directly - no helper methods needed. Use the type-first
`T[N]` syntax (the C-style `T name[N]` declarator is not accepted for fixed arrays):

```c
int[4] buf;
buf[0] = 10; buf[1] = 20; buf[2] = 30; buf[3] = 40;

for (int x in buf)
    printf("%d\n", x);
```

`array<T>` (heap-allocated, fixed-size) also works:

```c
array<int> arr;                 // array.cb is part of the runtime; no import needed
arr.init(3);
arr.set(0, 100); arr.set(1, 200); arr.set(2, 300);

for (int v in arr)
    printf("%d\n", v);
```

`array<T>.init(n)` gives every element the value `default`: struct elements are constructed,
pointer and interface slots are null, and primitive slots are zero-filled. `init_capacity(n)`
skips the primitive zero-fill for a buffer that is overwritten in full before it is read; under
`--sanitize=ownership` that buffer is poison-filled instead (`0xCD` bytes for integers, a `0xFF`
NaN for `float`/`double`) so a read-before-write is loud and deterministic.

`new T[n]` whose destination is an `array<T>` desugars to `init(n)` - a declaration, a direct
assignment, or a `return` from a function declared to return `array<T>`:

```c
array<double> d = new double[1024];          // zero-filled, count() == 1024
array<Node> make(int n) { return new Node[n]; }
auto a = new int[64];                        // deduces array<int>
int* raw = new int[64];                      // escape hatch: raw pointer, you manage the count
```

Only the `array<T>` form is zero-filled: a raw `T*` or a `T[]` view from `new T[n]` of a primitive
is not, and its elements are indeterminate until written.

`auto x = new T[n]` deduces `array<T>`. To keep a raw heap array and manage its size
yourself, spell the pointer type: `T* p = new T[n]`.

`a[i]` is an `alias` borrow of the live slot, the same contract as `get(i)`, so it is also an
assignable lvalue: `a[i] = v` stores into the slot exactly like a raw `T[n]` subscript. The
write goes through the borrow, so an owning element already in the slot is destructed first,
the same release `set(i, v)` performs.

```c
auto a = new int[4];
a[1] = 5;                    // in-place write, no set() needed
a[2] = a[1] + 1;
```

---

## Control Flow

### Ternary Operator (`? :`)

`condition ? trueValue : falseValue` - a compact conditional expression that evaluates to one of two values:

```c
int x = 10;
int abs_x = (x >= 0) ? x : -x;    // abs_x = 10

bool flag = true;
string label = flag ? "yes" : "no"; // label = "yes"
```

Both branches must produce compatible types. The ternary is an expression, so it can appear anywhere a value is expected:

```c
printf("sign: %s\n", (n > 0) ? "pos" : (n < 0) ? "neg" : "zero");
```

Both branches must also AGREE ON OWNERSHIP when the result is an owning value (a struct that owns
a resource, such as one with a `unique` field, an owning `string`, or a `list<T>`). One arm being
an owning value or temporary (a call result, `default`, a `move`) while the other borrows an
existing value is a compile error: adopting such a join would give the borrow arm's storage a
second destroyer, and borrowing it would leak the owning arm. Fix it either by `move`-ing the
borrowed side into a fresh value so both arms own, or by making both arms borrows:

```c
Box b = c ? makeBox() : other;        // error: arms differ in ownership
Box b = c ? makeBox() : move other;   // ok - both arms own
Box b = c ? other : other2;           // ok - both arms borrow (b borrows too)
```

The same rule applies to a POINTER join once BOTH sides are provable: one arm allocating (`new`, a
`move` of an owner, a call returning an owning pointer) while the other is a proven borrow (`&x`, a
pointer parameter, a local declared from one of those) leaks the allocating arm whenever it is
taken, so it is rejected too. A `nullptr` arm allocates nothing and is not a mismatch, and a join
whose ownership is merely unrecorded is left alone.

```c
Node* p = c ? &stack : new Node();    // error: the 'new' arm leaks when taken
Node* p = c ? makeNode() : new Node();// ok - both arms own
Node* p = c ? nullptr : new Node();   // ok - nothing to mismatch
```

### `break` and `continue`

`break` exits the nearest enclosing `while`, `for`, or `foreach` loop immediately. `continue` jumps to the loop's next iteration:

```c
// break - exit when sentinel found
int i = 0;
while (i < 100)
{
    if (i == 5) break;
    i++;
}
// i == 5

// continue - skip even numbers
for (int k = 0; k < 10; k++)
{
    if (k % 2 == 0) continue;
    printf("%d\n", k);   // prints 1 3 5 7 9
}
```

Both also work inside `foreach` and `do...while` loops.

### Pointer Arithmetic

CFlat follows C semantics: arithmetic on a typed pointer steps by **element size**, not by bytes.

```c
int* arr = new int[4];
arr[0] = 10; arr[1] = 20; arr[2] = 30; arr[3] = 40;

// ptr + int / ptr - int
int* p = arr + 1;      // points to arr[1]  (advance 4 bytes)
int* q = arr + 3;
int* r = q - 1;        // points to arr[2]

// Subscript on raw pointer
printf("%d\n", p[0]);  // 20
printf("%d\n", p[1]);  // 30

// p++ / p-- advance by sizeof(*p) elements
p = arr;
p++;                   // now points to arr[1]
p++;                   // now points to arr[2]
p--;                   // back to arr[1]

// p += n / p -= n
p = arr;
p += 3;                // points to arr[3]
p -= 2;                // points to arr[1]

// ptr - ptr -> element count (C ptrdiff_t)
int* start = arr;
int* end   = arr + 4;
int diff = (int)(end - start);   // 4  (not 16 bytes)
```

`i8*` (byte pointer) obeys the same rules - since `sizeof(i8) == 1`, `p++` and `p += n` advance by exactly one byte, as expected:

```c
i8* buf = (i8*)new i8[8];
i8* cursor = buf;
cursor++;              // advance 1 byte
cursor += 3;           // advance 3 more bytes
```

---

## Other Features

### Operator Overloading

Struct member overloads support `operator+`, `operator-`, `operator*`, `operator/`, `operator%`,
`operator&`, `operator|`, `operator^`, `operator<<`, `operator>>`, `operator==`, `operator!=`,
`operator<`, `operator<=`, `operator>`, `operator>=`, `operator+=`, `operator-=`, `operator*=`,
`operator/=`, `operator%=`, `operator<<=`, `operator>>=`, `operator&=`, `operator|=`, `operator^=`,
`operator++`, `operator--`, `operator[]`, `operator()`, `operator->`, `operator!`, and `operator~`.
A member operator on an lvalue left operand (`obj << 3`, `obj - 1`) runs on that object itself, as
unary operators and `+=` do; a temporary left operand is its own object, destroyed once. A `p?.field`
left operand of such an operator is the field itself (a zero value when `p` is null); a C++ class
field, or a type that also overloads the operator by value, works on a copy there.
A `(c ? a : b)` of two lvalues of one struct type is an lvalue for these operators, as in C++: the
operator runs on the chosen object (a `const` arm makes it read-only). A temporary or cast arm makes
the whole `?:` a value.

The allocator hooks `operator new` and `operator delete` and the string conversion hook are separate
runtime hooks; `operator bool` is a free function as described below:

```c
struct Vec2
{
    float x = 0;
    float y = 0;

    Vec2 operator+(Vec2 other) { Vec2 r; r.x = x + other.x; r.y = y + other.y; return r; }
    Vec2 operator*(float s)    { Vec2 r; r.x = x * s;       r.y = y * s;       return r; }
    bool operator==(Vec2 other) { return x == other.x && y == other.y; }
};

Vec2 a; a.x = 1; a.y = 2;
Vec2 b; b.x = 3; b.y = 4;
Vec2 c = a + b;          // (4, 6)
Vec2 d = a * 3.0f;       // (3, 6)
bool eq = (a == a);      // true
```

`operator bool` is a free function with the declaration shape `bool operator bool(T value) { ... }`.
For a struct VALUE, it is used only in `if`, `while`, `do-while`, and `for` conditions, the
condition of `?:`, operands of `&&` and `||`, unary `!`, and an explicit `(bool)value` cast.
It is never an implicit conversion for arithmetic, assignment, or call arguments. A pointer to a
struct keeps the ordinary pointer null test and does not dispatch through `operator bool`.

Conversion operators use the declaration shape `T operator T(Source value) { ... }`, where the
function is free, has exactly one by-value source parameter, and returns the target type. They are
used only by an explicit cast when the built-in cast is otherwise invalid; for example:

```c
struct Celsius { int degrees = 0; };
struct Fahrenheit { int degrees = 0; };

int operator int(Celsius value) { return value.degrees; }
Fahrenheit operator Fahrenheit(Celsius value)
{
    Fahrenheit result; result.degrees = value.degrees * 9 / 5 + 32; return result;
}

Celsius c; c.degrees = 20;
int degrees = (int)c;
Fahrenheit f = (Fahrenheit)c;
```

These operators never provide implicit conversion: assignment, return, and call arguments do not
invoke them. A cast whose target already has a built-in conversion keeps its built-in meaning.

#### Increment, dereference and member forwarding

Struct member overloads use these shapes:

```c
void operator++() { raw = raw + 1; }
void operator--() { raw = raw - 1; }
Thing* operator->() { return raw; }
Thing* operator*() { return raw; }
```

`++` and `--` are postfix-only in CFlat. They update the struct in place, and the expression value
is the object after the call; assigning `y = x++` therefore copies the updated object. Unary
`operator*` has no explicit parameters, while binary multiplication has one. Unary `operator+`,
`operator-`, `operator!`, and `operator~` also have no explicit parameters. The call operator uses
the ordinary function form with an empty or typed parameter list:

```c
struct Multiplier
{
    int factor = 3;
    int operator()(int value) { return factor * value; }
};

Multiplier times;
int result = times(4); // 12
```

`operator.` is not overloadable. On a struct value, `.` first resolves the struct's own member, then
forwards a miss through `operator->`; forwarding may chain through struct results until a pointer is
reached. Own members always win, and pointer/null-safe receiver behavior remains unchanged. The
null-conditional form applies the same forwarding after its null check:

```c
struct Box { Item* item = nullptr; Item* operator->() { return item; } };
Box? box = getBox();
int value = box?.field; // null stays nullable; non-null forwards to Item
```

`operator<<` and `operator>>` are overloadable too. The core `channel<T>` uses `operator>>` as a pipe - `src >> dst` forwards every value from one channel into another (see [Threading](THREADING.md)).

**Operator overloading binding rules:**

- **Left-operand dispatch.** `a op b` always calls `a.operator_op(b)`. The struct
  that owns the operator must be the *left* operand. Writing `3.0f * vec` fails if
  only `vec.operator*(float)` is defined; write `vec * 3.0f` instead.

- **Unary operators** are zero-parameter member functions named `operator-`,
  `operator!`, or `operator~`. Apply them with the standard prefix notation:
  `-v`, `!b`, `~bits`.

- **Operator chains on named variables work** (`a + b + c` is fine - each
  intermediate result is a temporary that carries the type and dispatches again).

- **Method calls on unnamed expression results are not supported.** Calling a
  method directly on a parenthesized expression or a string literal produces an
  "unknown function" error. Store the intermediate result first:

  ```c
  // BROKEN
  Vec2 n = (hitPt - center).normalize();  // "unknown function '(hitPt-center)'"
  string u = "hello".toUpper();           // "unknown function '\"hello\"'"

  // Correct: bind the intermediate to a name first
  Vec2 diff = hitPt - center;
  Vec2 n = diff.normalize();

  string s = "hello";
  string u = s.toUpper();
  ```

### Use `++` and `--` once per statement

`++` and `--` are postfix only: the expression gives the old value. Do not use them more than once in a
statement, and do not read the same variable again in that statement. Such code is easy to get wrong, and
its result is not something to rely on. Write one step per statement:

```cflat
int v = (*p++ << 8) | *p++;   // avoid: unclear when each step takes effect

int hi = *p; p++;             // clear
int lo = *p; p++;
int v = (hi << 8) | lo;
```

### Bitwise and Shift Operators

```c
int flags = 0b1010 & 0b1100;   // 0b1000 (AND)
int mask  = 0b1010 | 0b0101;   // 0b1111 (OR)
int xor   = 0b1010 ^ 0b1100;   // 0b0110 (XOR)
int left  = 1 << 4;             // 16
int right = 256 >> 3;           // 32
```

### Numeric Literals

```c
int    dec = 123;
int    hex = 0xFF;
int    oct = 077;
int    uns = 123u;
long   lng = 123L;
float  f   = 1.5f;
double d   = 1e3;    // 1000.0
```

**Default literal width.** A suffix-less literal is typed as the *smallest* type that
holds its value exactly. A floating literal is `float` when it round-trips through f32,
otherwise `double`; the `f` suffix always forces `float`. A double destination (including
an assignment, return, parameter, field, or brace-list element) or a double-typed sibling
operand gives unsuffixed floating literals under that arithmetic expression double width
before evaluation. This flows through parentheses, unary `+`/`-`, and both `?:` arms.
Overload ranking itself does not provide a destination context.

The `L` suffix gives an integer literal the target C `long` type when it fits (32-bit
on LLP64 and 64-bit on LP64); an `L` value too large for 32-bit `long` uses `i64`, and
`LL` always gives it `i64`.

- **Integers**: `5` is `i8`, `300` is `i16`, `100000` is `i32`, a value past `i32`
  is `i64`, and a value past `i64` (decimal, hex, or binary) is `i128`. Widening to a
  larger type is implicit. Initialization, assignment, and return also allow narrowing (for
  example, `i8 v = 300;` stores `44`); call arguments require an explicit cast to narrow.
  `auto` keeps the literal's type: `auto z = 2;` declares an `i8` and `auto z = 300;` an `i16`,
  so write `int z = 2;` for a counter or a sum. An imported C++ function or operator still reads
  such a local as C++ `int`, so `std.cout << z` prints `2`; a C++ `int&` cannot bind it.
- **The smallest value keeps its type.** `-2147483648` is `i32`, so `-2147483648 - 1` is `i32`
  arithmetic and wraps to `2147483647`. Cast to widen: `(i64)-2147483648 - 1`.
- **Overload resolution sees the inferred type.** In a set that overloads on integer
  width, `f(5)` picks `f(i8)` over `f(i32)` because `5` is typed `i8` - unlike C, where
  an unsuffixed literal is always `int`. This is by design; use a suffix (`5u`, `123L`)
  or a cast to steer the pick. Calls with a single candidate are unaffected (widening
  is implicit), and variadic arguments are promoted as in C.
- **Generic deduction is the exception.** A generic `T` deduced from an unsuffixed literal takes
  the C++ default type: `int` (or `long` when the value does not fit), `double` for a floating
  literal. So `first(7, 2)` deduces `T = int` and `first(300, 2)` compiles. Two literals that need
  different types widen to the larger one. C++ function-template deduction also uses `double`
  for built-in arithmetic expressions containing an unsuffixed floating literal, even when CFlat
  computes the expression as `float`.
- **Floating point**: without a double destination or double-typed sibling, an expression
  made only of unsuffixed floating literals is folded in double, then has type `float` if
  the folded value is exact in f32, otherwise `double`. Other expressions retain the
  literal and operand widths described above. Thus `auto` gives `double` for `1.0 / 3.0`
  and `float` for `1.0 / 4.0`.

```c
auto a = 1.5;    // float  - exact in f32
auto b = 0.1;    // double - not exact in f32
auto c = 1.5f;   // float  - explicit suffix
```

> A `float` destination supplies float context to an unsuffixed literal: `float f = 0.1;` is
> accepted and rounds to f32, while `auto x = 0.1;` has type `double`. Assigning a `double`
> variable to a `float` is also accepted and rounds to f32; neither conversion needs an explicit cast.

### Built-in Identifiers

```c
printf("file: %s\n",     __FILE__);
printf("function: %s\n", __FUNCTION__);
printf("line: %d\n",     __LINE__);
printf("platform: %d\n", __PLATFORM__);  // 64 or 32, set by -p flag
```

### Reserved Keywords and Intrinsics

The following identifiers are reserved by the compiler and cannot be used as
variable, function, struct, or namespace names.

**Hard keywords** (ANTLR lexer tokens - always reserved):

`annotation`, `as`, `auto`, `bool`, `break`, `case`, `cdecl`, `char`, `class`,
`const`, `continue`, `declspec`, `default`, `delete`, `do`, `double`, `else`,
`enum`, `extern`, `float`, `for`, `function`, `goto`, `if`, `in`, `inline`, `int`,
`interface`, `is`, `long`, `move`, `namespace`, `nameof`, `new`, `operator`,
`register`, `restrict`, `return`, `short`, `signed`, `sizeof`, `static`,
`stdcall`, `string`, `struct`, `switch`, `typedef`, `typeof`, `union`,
`unsigned`, `using`, `void`, `volatile`, `where`, `while`

`stdcall`, `cdecl`, and `declspec` are function specifiers (calling-convention /
`__declspec(...)` markers on an `extern` declaration); `inline` is the same family.

**Soft keywords** (text-matched by the listener - reserved in the positions where
they have syntactic meaning, but legal as identifiers in other positions):

`bond`, `define`, `from`, `framework`, `lib`, `lock`, `package`, `pri`, `program`, `vectorize`

Note: `program` remains required at the start of a managed-entry-point definition and
`program`/`package`/`framework` remain fixed import-form markers (see [`program` Keyword](#program-keyword)); all are legal ordinary identifiers elsewhere. `lib`, `define`, `from`, and `pri` are checked by text in their fixed import-clause positions. `in` is a hard keyword and cannot be used as a variable name at all.

**Reserved compiler intrinsics** (built-in pseudo-functions - cannot be redefined):

`annotationof`, `construct_at`, `embed`, `expect_error`, `is_assignable`, `is_const`, `is_copyable`,
`is_cpp_class`, `is_enum`, `is_interface`, `is_pointer`, `is_primitive`, `is_string`, `is_unique`, `json_const`, `nameof`,
`reflect`, `reflect_set`, `sizeof`, `typeof`, `xml_const`

**Compiler-recognized methods** (not reserved - you define them on a type, the
compiler auto-invokes them by name):

`copy` - the copy constructor for an owning value type (`string`, `wstring`,
containers, closures): `b = a.copy()` makes an independent deep copy instead of the
default move, and the compiler synthesizes `copy` calls when it must duplicate an
owned field or element rather than alias it. See
[Ownership / Lifetime](#ownership--lifetime-move-keyword).

If you accidentally use a reserved word as an identifier, the error message may
point to a nearby token rather than the reserved word itself. Check your names
against this list when the error location looks wrong.

### Compile-Time Conditionals (`if const`)

The `if const` statement evaluates its condition at compile time, eliminating dead branches from the generated code. Works at both function scope and file scope:

```c
if const (__PLATFORM__ == 64)
{
    // Only compiled on 64-bit platforms
    i64 bigNum = 0x123456789ABCDEF0;
}
else
{
    // Only compiled on 32-bit platforms
    i32 num = 0x12345678;
}
```

The untaken branch is discarded before type checking - it is never name-resolved
or code-generated. That is what lets each arm call APIs that only exist on its own
platform, and lets two arms define the same function without colliding.

**Chaining.** `else if const` selects the first arm whose condition is true, at both
scopes. The trailing `else` is optional:

```c
if const (__WINDOWS__)
{
    int platformId() { return 1; }
}
else if const (__MACOS__)
{
    int platformId() { return 2; }
}
else
{
    int platformId() { return 3; }
}
```

**What an arm may contain** depends on the scope. At file scope each arm holds
declarations - functions, structs, globals, `import`, `using`, and nested `if const`.
At function scope each arm holds ordinary statements.

**Conditions come from the compiler or the command line.** Besides the builtin macros
(`__PLATFORM__`, `__WINDOWS__`, `__MACOS__`, ...), a condition can read a global define
passed with `-D`:

```bash
cflat app.cb -DFEATURE_X -DLEVEL=7 -o app.exe
```

```c
if const (FEATURE_X && LEVEL >= 4)
{
    // compiled only when both defines say so
}
```

Defines are fixed for the whole compilation - a `.cb` source can read a define but can
neither add nor change one, which is what keeps module processing cacheable. A later `-D`
of the same name overwrites an earlier one, and the builtin macros cannot be redefined.
See [`doc/CLI.md`](CLI.md) for the full `-D` rules.

A define is a constant, not just a condition, so it also works as a global initializer, a
fixed array bound, or any other expression - including inside generic code, where it can
size a fixed array member of a generic struct and where `if const (DEFINE)` selects the arm
a generic body specializes to.

---

## `program` Keyword

`program` defines a struct-like construct with a managed entry point. The compiler auto-generates a `run(list<string>)` method that spawns a dedicated thread, installs a per-thread `BlockAllocator` (all heap allocations inside `main` are freed automatically on return), calls `main`, and joins the thread.

An unhandled C++ exception thrown from a program's `main` sets `exitCode` to `-1` and lets the program exit cleanly. In this iteration, objects owned by CFlat frames between the throw and the program boundary are not destroyed.

```c
import "list.cb";
import "thread.cb";

program MyApp
{
    int startFrom = 0;   // configurable field

    int main(move list<string> args)
    {
        return startFrom + args.count();
    }
};

extern int main()
{
    MyApp app;
    app.startFrom = 10;

    list<string> args;
    args.add("" + "a");
    args.add("" + "b");

    app.run(args);
    app.WaitForExit();
    return app.exitCode;   // 12
}
```

**Synthetic fields on `program`**:

| Field | Type | Description |
|-------|------|-------------|
| `exitCode` | `int` | Exit code returned by `main`; valid after `WaitForExit()` |
| `onStdout` | `Lambda<void(string)>` | Called for each line printed to stdout inside `main` (may capture state) |
| `onStderr` | `Lambda<void(string)>` | Called for each line printed to stderr inside `main` (may capture state) |
| `inbox` / `outbox` | `arena_channel<IMessage>*` | Zero-copy messaging mailbox; wire with `producer >> consumer`, then send via `outbox` and receive via `inbox` inside `main` (requires `import "arena_channel.cb"` and `useChannel = true` on both) |
| `useChannel` | `int` (0/1) | Opt-in flag: `producer >> consumer` only wires the arena mailbox when **both** programs set `useChannel = true` before the `>>`. Defaults to 0, so a pipe used only for stdout pays nothing for an arena channel. |

**Piping two programs**: `producer >> consumer` wires up to two paths in one step:
- **stdout -> stdin stream (always)**: the compiler synthesizes a `stream`, connects the producer's stdout to the consumer's stdin, and auto-closes it after the producer's `main` returns. So `printf` in the producer is read by `fgets` in the consumer - no hand-written `stream`/`close()`. (Equivalent to the explicit `producer >> s; s >> consumer;` form, which you use when you want to configure `bufferSize` or close manually.)
- **arena mailbox (opt-in)**: when **both** programs set `useChannel = true` before `>>`, the consumer's `inbox` is bound to the producer's `outbox` for structured `IMessage` passing. Without it, no arena channel is allocated.

```cpp
Producer p; Consumer c;
p.useChannel = true;   // both sides must opt in for the mailbox
c.useChannel = true;
p >> c;                // stdout->stdin wired always; arena mailbox wired here
c.run(a2); p.run(a1);  // run the consumer first (it blocks on inbox.recv())
p.WaitForExit(); c.WaitForExit();
```

Run the consumer and producer, then `WaitForExit()` on both; the synthesized stream is cleaned up at scope exit.

**Requirements**: `import "list.cb"` and `import "thread.cb"` must appear before the `program` definition.

---

## C Interop

CFlat can compile your own `.c` source, import another file's `main` as a program, and bind prebuilt C libraries via header extraction or vcpkg. See [`C_INTEROP.md`](C_INTEROP.md) for the full reference (`import "x.c"`, `import program`, `import package`, `import package-vcpkg`, and the `--c-*` / `--vcpkg-*` flags).

---

## WinMD / COM

CFlat can author a COM/WinRT object with `[winrt] class` (it lowers to a thin-pointer COM object with the WinRT HRESULT ABI and `HResult<T>`), consume WinRT metadata with `import "Foo.winmd";`, and emit a `.winmd` with `--emit-winmd`. See [`WINMD.md`](WINMD.md) for the full reference.

---

## Windows Application Manifest (`manifest` declaration)

A **file-scope `manifest` declaration** embeds a Win32 side-by-side application manifest directly into the emitted `.exe` as its `RT_MANIFEST` resource - no separate `app.manifest` file, no `mt.exe` step, no linker flag. It is the supported way to get **comctl32 v6 theming** and **per-monitor DPI awareness**.

```cflat
import "manifest.cb";

manifest ManifestDoc appManifest = { assembly = {
    dependency = { { dependentAssembly = { assemblyIdentity = {
        type = "win32", name = Manifest.commonControlsName,
        version = Manifest.commonControlsVersion, processorArchitecture = "*",
        publicKeyToken = Manifest.commonControlsToken, language = "*"
    } } } },
    application = { settings2016 = {
        dpiAwareness = DpiAwareness.PerMonitorV2, longPathAware = true
    } }
} };
```

That is the whole recipe most desktop apps want: the `dependency` block is comctl32 v6 (themed common controls), the `settings2016` block is PerMonitorV2 DPI. `core/ui_native/win32.cb` already declares exactly this, so an app built on `ui_native` inherits it and needs no `manifest` declaration of its own.

### Rules

- The declaration is **file scope only**, and its initializer must be a **compile-time literal** (a brace initializer over constants and enum values). No runtime expression can reach it - the XML is folded during compilation.
- The type is `ManifestDoc` from `core/manifest.cb`, whose field names **map one-to-one onto manifest XML elements and attributes**; a nested struct is a child element, a `string`/`bool`/enum field is an attribute, and a `[JsonText]` field is element text. So the struct tree in `core/manifest.cb` *is* the schema reference.
- A struct left entirely at `default` is **elided** from the XML, so you only pay for the blocks you fill in.
- **Fragments merge.** Several declarations - typically yours plus a core library's - are combined into one document. Two fragments that give a *different* text for the same `[JsonText]` setting are a compile error naming both locations.

### Field map (the blocks people actually use)

| `ManifestDoc` path | Manifest XML | Use it for |
|---|---|---|
| `assembly.assemblyIdentity` | root `<assemblyIdentity>` | naming a **signed** assembly - optional, and see the warning below |
| `assembly.dependency[].dependentAssembly.assemblyIdentity` | `<dependency><dependentAssembly><assemblyIdentity>` | comctl32 v6 themed controls |
| `assembly.application.settings2005.dpiAware` | `<ws2005:dpiAware>` | legacy DPI opt-in (`"true/pm"`) |
| `assembly.application.settings2016.dpiAwareness` | `<ws2016:dpiAwareness>` | `DpiAwareness.PerMonitorV2` |
| `assembly.application.settings2016.longPathAware` | `<ws2016:longPathAware>` | paths past `MAX_PATH` |
| `assembly.application.settings2019.activeCodePage` | `<ws2019:activeCodePage>` | `"UTF-8"` process code page |
| `assembly.trustInfo.security.requestedPrivileges.requestedExecutionLevel.level` | `<requestedExecutionLevel level=...>` | UAC elevation (`ExecutionLevel.requireAdministrator`) |
| `assembly.compatibility.application.supportedOS[].Id` | `<supportedOS Id=...>` | OS compatibility GUIDs (`Manifest.osWindows10`, ...) |

The `Manifest` namespace in `core/manifest.cb` carries the constants you would otherwise transcribe: `commonControlsName` / `commonControlsVersion` / `commonControlsToken`, and the `osWindows*` GUIDs.

### The root `assemblyIdentity` (and Win32 error 14001)

**Most desktop applications should not declare a root `assemblyIdentity` at all.** It names a *signed, side-by-side* assembly, and Windows validates it when it builds the process activation context - at **launch**, long after the compiler is done. A malformed one produces an exe that refuses to start with Win32 error **14001** (`ERROR_SXS_CANT_GEN_ACTCTX`), naming no field.

The compiler therefore checks the shape of the root identity **at the declaration**, on any host:

- `publicKeyToken` must be omitted, or be a 16 hex digit token - an **empty** `publicKeyToken` is the classic 14001 cause and is rejected by name.
- `version` must be four dot-separated decimal numbers (`"1.0.0.0"`).
- `name` must be non-empty.
- `type` must be `"win32"`.
- `processorArchitecture` must be one of `*`, `x86`, `amd64`, `ia64`, `arm`, `arm64`, `msil`.

A `dependentAssembly` identity is **not** checked this way - it names a foreign signed assembly whose token the compiler cannot verify. (`Manifest.commonControlsToken` is the correct one for comctl32.)

### Inspecting the generated XML

`--dump-manifest` writes the exact document that would be embedded as the resource, to a file or to stdout with `-`. It works with `--check`, and on any host:

```bash
cflat app.cb --check --dump-manifest -
```

---

## Application Metadata (`application` declaration)

A **file-scope `application` declaration** carries the OS-facing identity of the program - name,
version, identifier, copyright, icon - once, and the compiler routes it per target: a Windows
`RT_VERSION` + `RT_ICON` / `RT_GROUP_ICON` resource, a macOS `__TEXT,__info_plist` section, or a
full `.app` bundle. There is at most one per program.

```c
import "application.cb";

application AppInfo app = {
    name        = "MemPress Monitor",
    identifier  = "com.example.mempress",
    description = "Memory pressure monitor",
    company     = "Example Inc",
    copyright   = "(c) 2026 Example Inc",
    version     = { file = "0.11.0" },
    icon        = { { image = embed("icon-16.png") }, { image = embed("icon-32.png") } },
};
```

### Rules

The type is `AppInfo` from `core/application.cb`; that struct tree *is* the schema. The
initializer must be a compile-time literal, so every rule below is decided at the declaration on
any host and `--check` reports it:

- Exactly **one** `application` per program. A second names both locations. Libraries never
  declare one.
- `name` is required; every other field is optional and an empty field is omitted, not emitted
  empty.
- `version.file` / `version.product` are one to four dotted decimals, each below 65536. Missing
  trailing components are zero. `version.product` defaults to `version.file`.
- `icon` is either a list of PNGs - each square, each a distinct size out of
  16/32/48/64/128/256/512/1024 - or a single `.ico` / `.icns` file used as-is. An `.ico` on a
  macOS build, or an `.icns` on a Windows build, is an error.
- PNG set to `.ico` / `.icns` conversion is done by the compiler; no external tool is involved.

### Per-target output

| Target | Metadata | Icon |
|--------|----------|------|
| Windows | `RT_VERSION` in the same `.res` as the `manifest` | `RT_GROUP_ICON` id 1 + `RT_ICON` 1..N |
| macOS, `-o app` | `__TEXT,__info_plist` section (`otool -P` shows it) | not representable; `-v` prints a note |
| macOS, `-o App.app` | `Contents/Info.plist` + `Contents/PkgInfo` | `Contents/Resources/App.icns` |
| Linux | compile-time constants only | embedded PNG data only |

### Reading the values back

`core/application.cb` exposes the declared strings as compile-time constants on every target, so
an About box and the shell metadata cannot disagree:

```c
printf("%s %s\n", Application.name().data(), Application.version().data());
```

`Application.version()` reports `version.product` when it is set, else `version.file`. With no
`application` declaration all four accessors return the empty string, and
`Application.declared()` - the flag a library uses to skip application-only work - is `false`.

`Application.icon()` returns the platform's application-icon handle as a `void*`:

| Target | Handle | With no declaration |
|--------|--------|---------------------|
| Windows | `HICON` for the emitted `RT_GROUP_ICON` id 1, via `LoadIcon(GetModuleHandle(nullptr), 1)` | `nullptr` |
| macOS | `NSImage*` from `[[NSApplication sharedApplication] applicationIconImage]` | never `nullptr` - AppKit substitutes a generic image; a bare Mach-O gets it too, since only an `-o App.app` bundle carries the real icon |
| other | `nullptr` | `nullptr` |

A Windows program that calls `Application.icon()` must link `user32.lib`; importing
`ui_native/win32.cb` already does.

Both `ui_native` backends install the icon automatically when `Application.declared()` is true:
the Win32 host sets `WNDCLASSEX.hIcon`/`hIconSm` and sends `WM_SETICON` (`ICON_BIG` +
`ICON_SMALL`) to each top-level window it creates, so the title bar, taskbar and alt-tab all
show it. The Cocoa host does nothing: AppKit already reads the icon out of a bundle's plist,
and a bare Mach-O has no icon to install.

### Inspecting the generated metadata

`--dump-app-info` writes the folded fields plus the serialization for the target - the Win32
VERSIONINFO string table, or the macOS `Info.plist` XML - to a file or to stdout with `-`. It
works with `--check`, and on any host:

```bash
cflat app.cb --check --dump-app-info -
```

---

## JSON (lib/json.cb)

`json.cb` provides `JsonBuilder.toJson<T>` and `JsonBuilder.fromJson<T>`. It respects `[JsonName]` and `[Private]` annotations (requires `interfaces.cb`):

```c
import "json.cb";

annotation JsonName { string value; };
annotation Private  { };

struct Person
{
    [JsonName("full_name")]
    string name = default;
    int    age  = 0;
    [Private]
    string _token = default;
};

Person p;
p.name = "Alice";
p.age  = 30;
p._token = "secret";

string json = JsonBuilder.toJson(p);
// {"full_name":"Alice","age":30}   - _token omitted

Person p2 = JsonBuilder.fromJson<Person>(json);
// p2.name == "Alice", p2.age == 30
```

**Both functions must be called as `JsonBuilder.toJson` / `JsonBuilder.fromJson`.** The
bare unqualified form `fromJson<T>(...)` does not compile.

### Supported field types

| Field type | `toJson` | `fromJson` |
|------------|----------|------------|
| `int`, `long`, `ulong`, `bool`, `float` | yes | yes |
| `string` | yes | yes (heap-owned copy) |
| nested struct (value) | yes | yes |
| `list<int>`, `list<bool>`, `list<float>`, `list<string>` | yes | yes |
| `list<struct>` | yes | yes |
| pointer fields | yes: a null pointer and a pointer to a primitive emit `null`; a non-null struct / class pointer emits the pointee object; `unique C*` emits what `C*` would | no |

**String ownership in `fromJson`.** String fields in a deserialized struct are
heap-allocated copies (independent of the JSON input string). They are freed when
the struct goes out of scope. Strings inside a `list<string>` field are also
heap-copied at `add()` time, so the list owns them and they are freed with the list.

**Pointer fields are not read by `fromJson`.** A pointer field is written by `toJson` as described in the table, but `fromJson` on a struct that has one is a compile-time error. A self-referential pointer type (directly or through another struct) serializes each pointee through an out-of-line emitter, so compilation terminates. A runtime cycle (`n.next = &n`) recurses without end at run time; like C++ serializers, avoiding it is the user's responsibility.

### Embedding literal braces in strings

`{` and `}` in any string literal trigger interpolation. When you build a JSON
template or embed JSON text inside a string literal, use `{{` and `}}` to produce
literal brace characters:

```c
string template = "{{\"key\": \"{value}\"}}";   // {"key": "<value of 'value'>"}
string literal  = "result: {{value}}";           // "result: {value}"
```

---

## Debug Info

Pass `-g` to emit DWARF debug information for use with debuggers:

```bash
cflat.exe app.cb -o app.ll -g
```

---

## Compiler CLI

Every switch accepted by `cflat.exe`, grouped by purpose, is documented in the
command-line reference: [`doc/CLI.md`](CLI.md).

---

## Standard Library

`core/` is implicitly on the import search path. Only `runtime.cb` is auto-imported; all others require an explicit `import`.

Method-level API discovery is via the LSP (hover / completion / `--symbol`); this
table is a file index of what each library is for.

**Types & collections**

| File | Purpose |
|------|---------|
| `runtime.cb` | Allocator hooks (`new`, `delete`); exit/abort - **auto-imported** |
| `interfaces.cb` | `IString`, `IEnumerable<T>`, `IReflector`, `ITuple<T...>` |
| `string.cb` | `string` - owned/borrowed UTF-8 value type; `IString` implementation |
| `wstring.cb` | `wstring` - owned UTF-16 string for Win32 `...W` / WinRT APIs |
| `array.cb` | `array<T>` - owning fixed-size heap array with destructor support - **auto-imported** via `runtime.cb` |
| `list.cb` | `list<T>` - growable array |
| `span.cb` | `span<T>` - non-owning **noalias** window (`T[]` + len); for vectorization. See [HPC.md](HPC.md) |
| `view.cb` | `view<T>` - non-owning **may-alias** window (`T*` + len); sibling of `span<T>` |
| `hashset.cb` | `hashset<T>` - open-addressed set; T must be integer-like |
| `dictionary.cb` | `dictionary<K,V>` - hash map |
| `stack.cb` | `stack<T>` - LIFO |
| `queue.cb` | `queue<T>` - FIFO |
| `pair.cb` | `pair<A,B>` - two-field generic struct |
| `tuple.cb` | `tuple<T...>` - variadic heterogeneous value type |
| `function.cb` | Closure-environment memory primitives backing `function<T>` / lambdas |
| `guid.cb` | `Guid` - 128-bit GUID / RFC 4122 UUID |

**Math & numerics**

| File | Purpose |
|------|---------|
| `math.cb` | `Math` namespace: `abs`/`min`/`max`/`pow`/`sqrt`/`clamp`/`fma`, trig, rounding; constants `Math.PI`/`TAU`/`E`/`SQRT2`/`LN2`/`LN10` |
| `linear_math.cb` | Small fixed-size geometry value types with operator overloading: `vec2`/`vec3`/`vec4` (+ `f` float variants), `mat4`/`mat4f` (row-major, D3D left-handed), `quat`/`quatf`. dot/cross/normalize/lerp/reflect, project/lookAt/inverse, quaternion slerp. GLM-style; for *small* vectors - contrast `hpc/vecmath.cb` |
| `random.cb` | `Random` - splitmix64 PRNG with independent substreams (`jump`/`split`) |
| `intrinsic.cb` | Compiler intrinsics: `popcount`, `ctz`, `clz`, `prefetch`, `likely`/`unlikely`, `pause()`, `cycle_count`/`cycle_count_serialized` |

`cycle_count()` returns the raw hardware tick counter as a `u64` (lowers to `llvm.readcyclecounter`:
RDTSC on x86, `CNTVCT_EL0` on arm64). It is a *tick* count, not a wall-clock value - use it only
for deltas. The tick rate is target-specific and is not a CPU clock in general: x86 RDTSC ticks at
a GHz-scale invariant rate, while arm64's `CNTVCT_EL0` is a fixed ~24MHz timebase that does not
track the core clock. Compare deltas only against other deltas on the same target; never hard-code
a ticks-per-second constant. It is NON-serializing: out-of-order execution may
reorder instructions across the read, so `cycle_count_serialized()` (an LFENCE-bracketed read on
x86) is the choice for tight per-region measurement. Portable and unguarded, unlike time.cb's
x86-only `rdtscp()`/`lfence()`. Prefer it over the QPC-based `Stopwatch`/`Duration` in `time.cb`
when you need sub-100ns resolution and are comparing two counter reads; prefer `time.cb` when you
need a real wall-clock or millisecond duration.

**Memory & allocators**

| File | Purpose |
|------|---------|
| `memory.cb` | `operator new`/`delete` and the active-allocator slot |
| `arena.cb` | `Arena` - bump allocator |
| `arena_allocator.cb` | Mixed-size bump arena backed by the page pool |
| `page_pool.cb` | Process-global pool of 64 KB pages for slab/arena backing |
| `page_arena.cb` | Self-contained bump-allocation region for zero-copy transfer |
| `vmem.cb` | OS virtual-memory abstraction |
| `block_allocator.cb` | Block-based pooled allocator (used by `program` thread startup) |
| `bucket_allocator.cb` | Segregated free-list allocator (size-class buckets) |
| `entry_allocator.cb` | Variable-size bump allocator with per-page entry tables |
| `fit_allocator.cb` | Fit allocation strategy |
| `malloc_allocator.cb` | Thin wrapper around system malloc/free |

**Concurrency**

| File | Purpose |
|------|---------|
| `thread.cb` | `Thread` - OS thread wrapper |
| `threadpool.cb` | `ThreadPool` - priority work queue with `submit`/`then`/`drain` |
| `mutex.cb` | `mutex`, `condvar`, `lock` statement - synchronization primitives |
| `atomic.cb` | `atomic_counter` (increment/add/read), `atomic__i32` / `atomic__i64` (load/store/cas), `atomic_flag` - over LLVM atomic IR |
| `semaphore.cb` | `semaphore` - counting semaphore (`init`, `acquire`, `release`) |
| `latch.cb` | `latch` - one-shot countdown latch (`init`, `count_down`, `wait`) |
| `rwlock.cb` | `rwlock` - readers-writer lock |
| `barrier.cb` | Reusable (cyclic) thread barriers |
| `channel.cb` | `channel<T>` - blocking MPMC queue |
| `arena_channel.cb` | Bucket-backed allocator + zero-copy MPMC channel |
| `spsc_queue.cb` | `spsc_queue<T>` - wait-free single-producer/single-consumer ring |
| `stop_token.cb` | `StopSource` / `StopToken` - cooperative cancellation |
| `program.cb` | `program` construct runtime support (thread + allocator lifecycle) |

After importing `thread.cb`, a `Thread` worker can borrow a context pointer. The context
must stay alive until `join()` returns, and `join()` returns the worker's `int`:

```c
struct Context { int value = 41; };
int worker(void* raw) { return ((Context*)raw)->value + 1; }
extern int main() {
    Context ctx = Context(); Thread t; t.start(worker, (void*)&ctx);
    int result = t.join(); return result == 42 ? 0 : 1; }
```

**I/O, system & time**

| File | Purpose |
|------|---------|
| `filesystem.cb` | `File`, `Path`, `Directory` - file and directory operations |
| `cruntime.cb` | Raw C runtime bindings: `printf` family, stdout/stdin writers, `string.h`/`ctype.h` (hook-aware, VT-correct) |
| `terminal.cb` | Win32 console terminal utilities |
| `stream.cb` | Double-buffered text pipe between two `program` constructs |
| `process.cb` | Launch and communicate with a child process (set `captureStdout = true` before `run()`, read `stdoutText` after `WaitForExit()`) |
| `time.cb` | `TimePoint`, `Stopwatch`, `Timer`, `sleep`, `rdtscp`/`lfence` timing |
| `os.cb` | Platform dispatcher (imports `os.windows.cb` on Windows) - stateless free functions behind `namespace os`, see below |
| `os.windows.cb` | Windows platform externs: Win32 API and MSVC CRT |
| `network/socket.cb` | Platform-agnostic TCP/UDP socket API |
| `network/socket.windows.cb` | Winsock2 raw bindings (pulled in by `socket.cb` on Windows) |

**`os.*` capability surface**

`os.cb` is the one place a capability performs its actual system call; everything else in
`core/` reaches the OS only through it. The functions are stateless (a caller-owned `void**`
slot carries any state) so `os.*` never allocates a wrapper of its own - stateful wrapper
structs (`mutex`, `rwlock`, `semaphore`, `event`, `latch`, `thread`, ...) live in their own
`.cb` files and call into `os.*` underneath:

| Group | Functions |
|---|---|
| Time | `sleep_ms`, `monotonic_nanos`, `monotonic_freq`, `wallclock_filetime` |
| System info | `page_size`, `num_processors`, `cache_line_size`, `process_working_set_bytes`, `process_peak_working_set_bytes`, `process_private_bytes` |
| Virtual memory | `vm_reserve`, `vm_commit`, `vm_reserve_commit`, `vm_release` |
| Mutex | `mutex_lock(void** slot)`, `mutex_unlock`, `mutex_destroy` |
| Condition variable | `cond_init(void** slot)`, `cond_wait(void** cv, void** mtx)`, `cond_signal`, `cond_broadcast`, `cond_destroy` |
| Reader-writer lock | `rwlock_read_lock(void** slot)`, `rwlock_read_unlock`, `rwlock_write_lock`, `rwlock_write_unlock`, `rwlock_destroy` |
| Semaphore | `sem_new(i32 initial, i32 max) -> void*`, `sem_wait`, `sem_post(n)`, `sem_destroy` |
| Event | `event_new() -> void*`, `event_set`, `event_wait`, `event_destroy` |
| Thread | `thread_create(function<void(void*)> start, void* arg) -> void*`, `thread_join`, `thread_timed_join`, `thread_detach`, `thread_kill`, `thread_set_affinity`, `thread_yield`, `thread_current_id`, `thread_hardware_concurrency` |
| Terminal | `term_make_raw`, `term_restore`, `term_poll_in`, `term_read_byte`, `term_get_size`, `std_write`, `std_stream` |
| Filesystem | `mkdir`, `rmdir`, `is_dir`, `access`, `unlink`, `rename`, `getcwd`, `chdir`, `opendir`/`readdir_name`/`closedir`, `realpath`, temp-path and directory-enumeration helpers |

Prefer the stateful wrapper struct for your own code (`mutex`, `thread`, `latch`, and so on) -
`os.*` is the substrate they are built on, useful directly mainly when writing a new
concurrency primitive or porting one that needs a raw platform handle.

**Serialization & text**

| File | Purpose |
|------|---------|
| `json.cb` | `JsonBuilder.toJson<T>` / `fromJson<T>` - JSON serialization |
| `xml.cb` | `XmlBuilder` - struct-to-XML via the `reflect` intrinsic |
| `regex.cb` | `Regex` - Thompson-NFA (linear-time) regex; capture groups. See [REGEX.md](REGEX.md) |

**COM / WinRT**

| File | Purpose |
|------|---------|
| `com.cb` | Shared COM/WinRT helpers: well-known IIDs and HRESULT codes. See [WINMD.md](WINMD.md) |
| `winrt.cb` | WinRT runtime plumbing: HSTRING bridge, activation, async polling. See [WINMD.md](WINMD.md) |

**Graphics**

| File | Purpose |
|------|---------|
| `graphic/bitmap.cb` | `Bitmap` - load/create/save Windows BMP files; `BitmapPixel` struct |

**HPC** (see [HPC.md](HPC.md))

| File | Purpose |
|------|---------|
| `hpc/parallel.cb` | `parallel_for_n` / `parallel_reduce<T>` (raw-thread and ThreadPool) data parallelism |
| `hpc/vecmath.cb` | BLAS level-1 style dense vector kernels over `double[]` (large dynamic vectors; small fixed `vec3`/`mat4` geometry is in `linear_math.cb`) |
| `hpc/densemat.cb` | Dense row-major matrix kernels (BLAS level-2/3 style) |
| `hpc/factor.cb` | Dense matrix factorization + triangular solve |
| `hpc/sparse.cb` | Compressed sparse row (CSR) matrix and sparse mat-vec |
| `hpc/solvers.cb` | Iterative sparse linear solvers |
| `hpc/stencil.cb` | Structured-grid stencil kernels (finite-difference PDEs) |
| `hpc/scan.cb` | Reductions, prefix sums, and streaming statistics over `double[]` |
| `hpc/fft.cb` | Iterative in-place radix-2 Cooley-Tukey FFT |

**Diagnostics**

| File | Purpose |
|------|---------|
| `diagnostic/heap_audit.cb` | Opt-in heap leak detector (front end). See [CLI.md](CLI.md) `--heap-audit` |
| `diagnostic/thread_fuzz.cb` | Seeded randomized thread-scheduling fuzzer |

---
