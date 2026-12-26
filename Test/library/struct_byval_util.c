/* Real-C fixture for the struct-by-value ABI test. Compiled by clang-cl on import;
   the object is linked by lld-link. The CFlat side auto-registers each struct as a
   CFlat type and calls these functions across the C ABI - exercising the Win64/Win32
   coerce-to-int (sizes 1/2/4/8), byval pointer (other sizes), and sret return paths. */

struct Byte1 { char b; };                          /* 1 byte  -> CoerceToInt(i8)  */
struct Byte4 { int x; };                           /* 4 bytes -> CoerceToInt(i32) */
struct Pair  { int x; int y; };                    /* 8 bytes -> CoerceToInt(i64) */
struct Med   { int a; int b; int c; };             /* 12 bytes -> ByVal/SRet      */
struct Big   { double a; double b; double c; };    /* 24 bytes -> ByVal/SRet      */

/* Constructors (struct-by-value return) */
struct Byte1 make_byte1(char b) { struct Byte1 r; r.b = b; return r; }
struct Byte4 make_byte4(int x)  { struct Byte4 r; r.x = x; return r; }
struct Pair  make_pair (int x, int y) { struct Pair  r; r.x = x; r.y = y; return r; }
struct Med   make_med  (int a, int b, int c) { struct Med r; r.a=a; r.b=b; r.c=c; return r; }
struct Big   make_big  (double a, double b, double c) { struct Big r; r.a=a; r.b=b; r.c=c; return r; }

/* Consumers (struct-by-value parameter) */
int    sum_byte1(struct Byte1 r) { return (int)r.b; }
int    sum_byte4(struct Byte4 r) { return r.x; }
int    sum_pair (struct Pair  r) { return r.x + r.y; }
int    sum_med  (struct Med   r) { return r.a + r.b + r.c; }
double sum_big  (struct Big   r) { return r.a + r.b + r.c; }

/* Mixed: struct param plus regular scalar args (exercise non-first slot too). */
int scaled_pair(int factor, struct Pair r, int bias)
{
    return factor * (r.x + r.y) + bias;
}

/* Round-trip: struct in, struct out, with a mutation. */
struct Big bump_big(struct Big r, double delta)
{
    r.a += delta;
    r.b += delta;
    r.c += delta;
    return r;
}

/* --- Odd sizes that exercise the non-power-of-2 ByVal path on both platforms. --- */
struct Two   { short a; short b; };                              /* 4 bytes -> CoerceToInt(i32) but built from shorts (field alignment matters) */
struct Tri   { char a; char b; char c; };                        /* 3 bytes -> ByVal/SRet on both (not in {1,2,4,8}) */
struct Sev   { char a, b, c, d, e, f, g; };                      /* 7 bytes -> ByVal/SRet on both */

struct Two make_two(short a, short b) { struct Two r; r.a=a; r.b=b; return r; }
int sum_two(struct Two r) { return (int)r.a + (int)r.b; }

struct Tri make_tri(char a, char b, char c) { struct Tri r; r.a=a; r.b=b; r.c=c; return r; }
int sum_tri(struct Tri r) { return (int)r.a + (int)r.b + (int)r.c; }

struct Sev make_sev(char a, char b, char c, char d, char e, char f, char g)
{ struct Sev r; r.a=a; r.b=b; r.c=c; r.d=d; r.e=e; r.f=f; r.g=g; return r; }
int sum_sev(struct Sev r) { return (int)r.a + (int)r.b + (int)r.c + (int)r.d + (int)r.e + (int)r.f + (int)r.g; }

/* --- Single-float / single-double structs: MSVC x64 passes structs of size {1,2,4,8}
   in a GPR even when the only field is a float/double (no HFA on Windows). The CFlat
   recipe must use CoerceToInt(iN), not an XMM path. --- */
struct Flt { float  f; };  /* 4 bytes  -> CoerceToInt(i32) */
struct Dbl { double d; };  /* 8 bytes  -> CoerceToInt(i64) */

struct Flt make_flt(float  f) { struct Flt r; r.f = f; return r; }
struct Dbl make_dbl(double d) { struct Dbl r; r.d = d; return r; }
float  get_flt(struct Flt r) { return r.f; }
double get_dbl(struct Dbl r) { return r.d; }

/* --- Mixed-type struct: int + double with 4 bytes of padding in between.
   sizeof == 16 on both platforms (4 + 4 padding + 8). ByVal/SRet on both. --- */
struct Mix { int i; double d; };

struct Mix make_mix(int i, double d) { struct Mix r; r.i = i; r.d = d; return r; }
double mix_combine(struct Mix r) { return (double)r.i + r.d; }

/* --- Nested struct field. Pair must be registered before Nested (RegisterCRecords
   walks records in source order; the body of Nested references Pair as a value field). --- */
struct Nested { struct Pair p; int extra; };  /* 12 bytes -> ByVal/SRet on both */

struct Nested make_nested(int x, int y, int extra)
{ struct Nested r; r.p.x = x; r.p.y = y; r.extra = extra; return r; }
int nested_sum(struct Nested r) { return r.p.x + r.p.y + r.extra; }

/* --- Struct containing a pointer field. On Win64: sizeof==16 (ByVal). On Win32:
   sizeof==8 (CoerceToInt(i64)). --- */
struct PtrFld { int* p; int n; };

struct PtrFld make_ptrfld(int* p, int n) { struct PtrFld r; r.p = p; r.n = n; return r; }
int ptrfld_load(struct PtrFld r) { return r.p ? *(r.p) + r.n : -1; }

/* --- Register exhaustion: six struct-by-value params (each 8 bytes -> CoerceToInt
   on Win64). Win64 has 4 GPRs for args (RCX/RDX/R8/R9); the remaining 2 go on the
   stack. Validates the recipe + call-site lowering past the register window. --- */
int sum_six_pairs(struct Pair a, struct Pair b, struct Pair c,
                  struct Pair d, struct Pair e, struct Pair f)
{
    return (a.x + a.y) + (b.x + b.y) + (c.x + c.y) +
           (d.x + d.y) + (e.x + e.y) + (f.x + f.y);
}

/* T190: exhausted AAPCS64 argument-register banks keep each aggregate whole. */
struct T190CD { char c; double d; };
struct T190Mid { int a; int b; double d; };
struct T190Small { int a; int b; };
struct T190HFA { double a; double b; };

static int t190_weighted7(int a, int b, int c, int d, int e, int f, int g)
{
    return a + 2*b + 3*c + 4*d + 5*e + 6*f + 7*g;
}

int t190_many_cd(int a, int b, int c, int d, int e, int f, int g, struct T190CD s)
{
    return t190_weighted7(a,b,c,d,e,f,g) + (int)s.c*100 + (int)s.d*1000;
}
int t190_many_mid(int a, int b, int c, int d, int e, int f, int g, struct T190Mid s)
{
    return t190_weighted7(a,b,c,d,e,f,g) + s.a*100 + s.b*1000 + (int)s.d*10000;
}
int t190_many_mid_tail(int a, int b, int c, int d, int e, int f, int g,
                       struct T190Mid s, int tail)
{
    return t190_weighted7(a,b,c,d,e,f,g) + s.a*100 + s.b*1000 +
           (int)s.d*10000 + tail*100000;
}
int t190_six_cd(int a, int b, int c, int d, int e, int f, struct T190CD s)
{
    return a + 2*b + 3*c + 4*d + 5*e + 6*f + (int)s.c*100 + (int)s.d*1000;
}
int t190_seven_small(int a, int b, int c, int d, int e, int f, int g,
                     struct T190Small s)
{
    return t190_weighted7(a,b,c,d,e,f,g) + s.a*100 + s.b*1000;
}
int t190_seven_hfa(double a, double b, double c, double d, double e, double f, double g,
                   struct T190HFA s)
{
    return (int)(a+b+c+d+e+f+g) + (int)s.a*100 + (int)s.b*1000;
}

int t190_export_mid(int, int, int, int, int, int, int, struct T190Mid);
int t190_export_cd(int, int, int, int, int, int, int, struct T190CD);
int t190_call_export_mid(int a, int b, int c, int d, int e, int f, int g,
                         struct T190Mid s)
{
    return t190_export_mid(a,b,c,d,e,f,g,s);
}
int t190_call_export_cd(int a, int b, int c, int d, int e, int f, int g,
                        struct T190CD s)
{
    return t190_export_cd(a,b,c,d,e,f,g,s);
}
typedef int (*t190_cd_callback)(int, int, int, int, int, int, int, struct T190CD);
typedef int (*t190_mid_callback)(int, int, int, int, int, int, int, struct T190Mid);
int t190_invoke_cd_callback(t190_cd_callback cb, int a, int b, int c, int d, int e,
                            int f, int g, struct T190CD s)
{
    return cb(a,b,c,d,e,f,g,s);
}
int t190_invoke_mid_callback(t190_mid_callback cb, int a, int b, int c, int d, int e,
                             int f, int g, struct T190Mid s)
{
    return cb(a,b,c,d,e,f,g,s);
}

struct T190Triplet { int a; int b; int c; };
struct T190NineBytes { char bytes[9]; };
int t190_export_triplet6(int,int,int,int,int,int,struct T190Triplet);
int t190_export_triplet7(int,int,int,int,int,int,int,struct T190Triplet);
int t190_export_nine7(int,int,int,int,int,int,int,struct T190NineBytes);
int t190_call_export_triplet6(int a,int b,int c,int d,int e,int f,struct T190Triplet s)
{
    return t190_export_triplet6(a,b,c,d,e,f,s);
}
int t190_call_export_triplet7(int a,int b,int c,int d,int e,int f,int g,struct T190Triplet s)
{
    return t190_export_triplet7(a,b,c,d,e,f,g,s);
}
typedef int (*t190_triplet_callback6)(int,int,int,int,int,int,struct T190Triplet);
typedef int (*t190_triplet_callback7)(int,int,int,int,int,int,int,struct T190Triplet);
int t190_invoke_triplet_callback6(t190_triplet_callback6 cb,int a,int b,int c,int d,int e,int f,
                                  struct T190Triplet s)
{
    return cb(a,b,c,d,e,f,s);
}
int t190_invoke_triplet_callback7(t190_triplet_callback7 cb,int a,int b,int c,int d,int e,int f,
                                  int g,struct T190Triplet s)
{
    return cb(a,b,c,d,e,f,g,s);
}
int t190_call_export_nine7(int a,int b,int c,int d,int e,int f,int g,struct T190NineBytes s)
{
    return t190_export_nine7(a,b,c,d,e,f,g,s);
}

/* --- function<> C-ABI legs (T77): a 24-byte aggregate crossing a function pointer. Every call
   through a function<> uses the C ABI of its signature, so these must agree with clang. --- */
struct T77Big { long long a, b, c; };
typedef long long (*t77_fn)(int, struct T77Big, double, short);
typedef struct T77Big (*t77_mk_fn)(int);
struct T77Ops { t77_fn cb; int tag; };

long long t77_c_big(int x, struct T77Big s, double d, short sh)
{
    return x * 2 + s.a * 3 + s.b * 5 + s.c * 7 + (long long)(d * 11) + sh * 13;
}
struct T77Big t77_c_mk(int n) { struct T77Big r; r.a = n; r.b = n + 1; r.c = n + 2; return r; }

t77_fn   t77_get_big(void) { return t77_c_big; }
t77_mk_fn t77_get_mk(void) { return t77_c_mk; }
t77_fn   t77_ident_fn(t77_fn f) { return f; }
long long t77_call_with(t77_fn f, long long a)
{
    struct T77Big b; b.a = a; b.b = 2; b.c = 3;
    return f(4, b, 2.5, (short)-6);
}
struct T77Ops t77_make_ops(void) { struct T77Ops o; o.cb = t77_c_big; o.tag = 9; return o; }

/* Round 2 fixtures: a narrow integer argument after a lowered struct, through a C pointer. */
typedef long long (*t77_sfn)(struct T77Big, short);
typedef unsigned long long (*t77_ufn)(struct T77Big, unsigned short);
long long t77_c_short(struct T77Big s, short v) { return (long long)v * 2 + s.a; }
unsigned long long t77_c_ushort(struct T77Big s, unsigned short v) { return (unsigned long long)v + (unsigned long long)s.a; }
t77_sfn  t77_get_short(void)  { return t77_c_short; }
t77_ufn  t77_get_ushort(void) { return t77_c_ushort; }

typedef short (*t77_cb_short)(struct T77Big);
typedef char (*t77_cb_char)(struct T77Big);
typedef unsigned char (*t77_cb_uchar)(struct T77Big);
typedef unsigned short (*t77_cb_ushort)(struct T77Big);
typedef _Bool (*t77_cb_bool)(struct T77Big);
long long t77_call_cb_short(t77_cb_short f, struct T77Big b) { return f(b); }
long long t77_call_cb_char(t77_cb_char f, struct T77Big b) { return f(b); }
long long t77_call_cb_uchar(t77_cb_uchar f, struct T77Big b) { return f(b); }
long long t77_call_cb_ushort(t77_cb_ushort f, struct T77Big b) { return f(b); }
long long t77_call_cb_bool(t77_cb_bool f, struct T77Big b) { return f(b); }
typedef short (*t77_cb_short_int)(int);
long long t77_call_cb_short_int(t77_cb_short_int f, int value) { return f(value); }

/* CFlat-defined 'extern alias' struct return called from C: the alias contract is CFlat-side
   only, so the C ABI lowering must stay the plain by-value return (two ints -> one i64). */
struct AliasRet { int x; int y; };
struct AliasRet cflat_alias_ret(void);
int call_cflat_alias_ret(void) { struct AliasRet r = cflat_alias_ret(); return r.x * 10 + r.y; }

/* Small struct by value on the stack (scs_*): AArch64 stack packing against clang's i64 units.
   Each type: direct call, C->CFlat callback, CFlat function variable, C->CFlat->C extern. */
typedef struct ScsC1 { char a; } ScsC1;
typedef struct ScsC2 { char a, b; } ScsC2;
typedef struct ScsC3 { char a[3]; } ScsC3;
typedef struct ScsC5 { char a[5]; } ScsC5;
typedef struct ScsH3 { short a[3]; } ScsH3;
typedef struct ScsIC { int a; char b; } ScsIC;
typedef struct ScsBF { unsigned a : 3; unsigned b : 5; } ScsBF;
typedef struct ScsNest { ScsC2 p; char c; } ScsNest;
typedef union ScsUN { char c[2]; short s; } ScsUN;
enum SEN_E { SEN_A = 1, SEN_B = 2 };
typedef struct ScsEN { enum SEN_E e; } ScsEN;
typedef struct ScsS12 { int a, b, c; } ScsS12;
typedef struct ScsS16 { long long a, b; } ScsS16;
typedef struct __attribute__((aligned(16))) ScsS16A { long long a, b; } ScsS16A;
typedef struct ScsHFA { double a, b; } ScsHFA;
long long scs_p7_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC1 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsC1)(int,int,int,int,int,int,int,ScsC1,char,short,int,double);
long long scs_cb_p7_ScsC1(scs_cbfn_p7_ScsC1 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC1 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC1 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC1 v, char c, short s, int k, double d) { return scs_cf_p7_ScsC1(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsC1)(int,int,int,int,int,int,int,int,ScsC1,char,short,int,double);
long long scs_cb_p8_ScsC1(scs_cbfn_p8_ScsC1 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, char c, short s, int k, double d) { return scs_cf_p8_ScsC1(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, ScsC1 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a) + 100000000LL*(w.a) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsC1)(int,int,int,int,int,int,int,int,ScsC1,ScsC1,char,int);
long long scs_cb_two_ScsC1(scs_cbfn_two_ScsC1 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, ScsC1 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, ScsC1 w, char c, int k);
long long scs_ext_two_ScsC1(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC1 v, ScsC1 w, char c, int k) { return scs_cf_two_ScsC1(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC2 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a + 2*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsC2)(int,int,int,int,int,int,int,ScsC2,char,short,int,double);
long long scs_cb_p7_ScsC2(scs_cbfn_p7_ScsC2 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC2 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC2 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC2 v, char c, short s, int k, double d) { return scs_cf_p7_ScsC2(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsC2)(int,int,int,int,int,int,int,int,ScsC2,char,short,int,double);
long long scs_cb_p8_ScsC2(scs_cbfn_p8_ScsC2 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, char c, short s, int k, double d) { return scs_cf_p8_ScsC2(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, ScsC2 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b) + 100000000LL*(w.a + 2*w.b) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsC2)(int,int,int,int,int,int,int,int,ScsC2,ScsC2,char,int);
long long scs_cb_two_ScsC2(scs_cbfn_two_ScsC2 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, ScsC2 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, ScsC2 w, char c, int k);
long long scs_ext_two_ScsC2(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC2 v, ScsC2 w, char c, int k) { return scs_cf_two_ScsC2(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC3 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2]) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsC3)(int,int,int,int,int,int,int,ScsC3,char,short,int,double);
long long scs_cb_p7_ScsC3(scs_cbfn_p7_ScsC3 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC3 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC3 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC3 v, char c, short s, int k, double d) { return scs_cf_p7_ScsC3(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2]) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsC3)(int,int,int,int,int,int,int,int,ScsC3,char,short,int,double);
long long scs_cb_p8_ScsC3(scs_cbfn_p8_ScsC3 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, char c, short s, int k, double d) { return scs_cf_p8_ScsC3(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, ScsC3 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2]) + 100000000LL*(w.a[0] + 2*w.a[1] + 3*w.a[2]) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsC3)(int,int,int,int,int,int,int,int,ScsC3,ScsC3,char,int);
long long scs_cb_two_ScsC3(scs_cbfn_two_ScsC3 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, ScsC3 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, ScsC3 w, char c, int k);
long long scs_ext_two_ScsC3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC3 v, ScsC3 w, char c, int k) { return scs_cf_two_ScsC3(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC5 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2] + 4*v.a[3] + 5*v.a[4]) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsC5)(int,int,int,int,int,int,int,ScsC5,char,short,int,double);
long long scs_cb_p7_ScsC5(scs_cbfn_p7_ScsC5 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC5 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC5 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsC5 v, char c, short s, int k, double d) { return scs_cf_p7_ScsC5(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2] + 4*v.a[3] + 5*v.a[4]) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsC5)(int,int,int,int,int,int,int,int,ScsC5,char,short,int,double);
long long scs_cb_p8_ScsC5(scs_cbfn_p8_ScsC5 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, char c, short s, int k, double d) { return scs_cf_p8_ScsC5(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, ScsC5 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2] + 4*v.a[3] + 5*v.a[4]) + 100000000LL*(w.a[0] + 2*w.a[1] + 3*w.a[2] + 4*w.a[3] + 5*w.a[4]) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsC5)(int,int,int,int,int,int,int,int,ScsC5,ScsC5,char,int);
long long scs_cb_two_ScsC5(scs_cbfn_two_ScsC5 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, ScsC5 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, ScsC5 w, char c, int k);
long long scs_ext_two_ScsC5(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsC5 v, ScsC5 w, char c, int k) { return scs_cf_two_ScsC5(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsH3 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2]) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsH3)(int,int,int,int,int,int,int,ScsH3,char,short,int,double);
long long scs_cb_p7_ScsH3(scs_cbfn_p7_ScsH3 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsH3 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsH3 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsH3 v, char c, short s, int k, double d) { return scs_cf_p7_ScsH3(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2]) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsH3)(int,int,int,int,int,int,int,int,ScsH3,char,short,int,double);
long long scs_cb_p8_ScsH3(scs_cbfn_p8_ScsH3 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, char c, short s, int k, double d) { return scs_cf_p8_ScsH3(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, ScsH3 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a[0] + 2*v.a[1] + 3*v.a[2]) + 100000000LL*(w.a[0] + 2*w.a[1] + 3*w.a[2]) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsH3)(int,int,int,int,int,int,int,int,ScsH3,ScsH3,char,int);
long long scs_cb_two_ScsH3(scs_cbfn_two_ScsH3 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, ScsH3 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, ScsH3 w, char c, int k);
long long scs_ext_two_ScsH3(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsH3 v, ScsH3 w, char c, int k) { return scs_cf_two_ScsH3(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsIC v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a + 2*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsIC)(int,int,int,int,int,int,int,ScsIC,char,short,int,double);
long long scs_cb_p7_ScsIC(scs_cbfn_p7_ScsIC f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsIC v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsIC v, char c, short s, int k, double d);
long long scs_ext_p7_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsIC v, char c, short s, int k, double d) { return scs_cf_p7_ScsIC(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsIC)(int,int,int,int,int,int,int,int,ScsIC,char,short,int,double);
long long scs_cb_p8_ScsIC(scs_cbfn_p8_ScsIC f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, char c, short s, int k, double d);
long long scs_ext_p8_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, char c, short s, int k, double d) { return scs_cf_p8_ScsIC(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, ScsIC w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b) + 100000000LL*(w.a + 2*w.b) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsIC)(int,int,int,int,int,int,int,int,ScsIC,ScsIC,char,int);
long long scs_cb_two_ScsIC(scs_cbfn_two_ScsIC f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, ScsIC w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, ScsIC w, char c, int k);
long long scs_ext_two_ScsIC(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsIC v, ScsIC w, char c, int k) { return scs_cf_two_ScsIC(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsBF v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a + 2*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsBF)(int,int,int,int,int,int,int,ScsBF,char,short,int,double);
long long scs_cb_p7_ScsBF(scs_cbfn_p7_ScsBF f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsBF v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsBF v, char c, short s, int k, double d);
long long scs_ext_p7_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsBF v, char c, short s, int k, double d) { return scs_cf_p7_ScsBF(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsBF)(int,int,int,int,int,int,int,int,ScsBF,char,short,int,double);
long long scs_cb_p8_ScsBF(scs_cbfn_p8_ScsBF f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, char c, short s, int k, double d);
long long scs_ext_p8_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, char c, short s, int k, double d) { return scs_cf_p8_ScsBF(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, ScsBF w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b) + 100000000LL*(w.a + 2*w.b) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsBF)(int,int,int,int,int,int,int,int,ScsBF,ScsBF,char,int);
long long scs_cb_two_ScsBF(scs_cbfn_two_ScsBF f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, ScsBF w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, ScsBF w, char c, int k);
long long scs_ext_two_ScsBF(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsBF v, ScsBF w, char c, int k) { return scs_cf_two_ScsBF(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsNest v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.p.a + 2*v.p.b + 3*v.c) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsNest)(int,int,int,int,int,int,int,ScsNest,char,short,int,double);
long long scs_cb_p7_ScsNest(scs_cbfn_p7_ScsNest f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsNest v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsNest v, char c, short s, int k, double d);
long long scs_ext_p7_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsNest v, char c, short s, int k, double d) { return scs_cf_p7_ScsNest(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.p.a + 2*v.p.b + 3*v.c) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsNest)(int,int,int,int,int,int,int,int,ScsNest,char,short,int,double);
long long scs_cb_p8_ScsNest(scs_cbfn_p8_ScsNest f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, char c, short s, int k, double d);
long long scs_ext_p8_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, char c, short s, int k, double d) { return scs_cf_p8_ScsNest(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, ScsNest w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.p.a + 2*v.p.b + 3*v.c) + 100000000LL*(w.p.a + 2*w.p.b + 3*w.c) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsNest)(int,int,int,int,int,int,int,int,ScsNest,ScsNest,char,int);
long long scs_cb_two_ScsNest(scs_cbfn_two_ScsNest f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, ScsNest w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, ScsNest w, char c, int k);
long long scs_ext_two_ScsNest(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsNest v, ScsNest w, char c, int k) { return scs_cf_two_ScsNest(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsUN v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.s) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsUN)(int,int,int,int,int,int,int,ScsUN,char,short,int,double);
long long scs_cb_p7_ScsUN(scs_cbfn_p7_ScsUN f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsUN v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsUN v, char c, short s, int k, double d);
long long scs_ext_p7_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsUN v, char c, short s, int k, double d) { return scs_cf_p7_ScsUN(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.s) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsUN)(int,int,int,int,int,int,int,int,ScsUN,char,short,int,double);
long long scs_cb_p8_ScsUN(scs_cbfn_p8_ScsUN f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, char c, short s, int k, double d);
long long scs_ext_p8_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, char c, short s, int k, double d) { return scs_cf_p8_ScsUN(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, ScsUN w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.s) + 100000000LL*(w.s) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsUN)(int,int,int,int,int,int,int,int,ScsUN,ScsUN,char,int);
long long scs_cb_two_ScsUN(scs_cbfn_two_ScsUN f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, ScsUN w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, ScsUN w, char c, int k);
long long scs_ext_two_ScsUN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsUN v, ScsUN w, char c, int k) { return scs_cf_two_ScsUN(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsEN v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*((int)v.e * 7) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsEN)(int,int,int,int,int,int,int,ScsEN,char,short,int,double);
long long scs_cb_p7_ScsEN(scs_cbfn_p7_ScsEN f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsEN v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsEN v, char c, short s, int k, double d);
long long scs_ext_p7_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsEN v, char c, short s, int k, double d) { return scs_cf_p7_ScsEN(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*((int)v.e * 7) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsEN)(int,int,int,int,int,int,int,int,ScsEN,char,short,int,double);
long long scs_cb_p8_ScsEN(scs_cbfn_p8_ScsEN f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, char c, short s, int k, double d);
long long scs_ext_p8_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, char c, short s, int k, double d) { return scs_cf_p8_ScsEN(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, ScsEN w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*((int)v.e * 7) + 100000000LL*((int)w.e * 7) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsEN)(int,int,int,int,int,int,int,int,ScsEN,ScsEN,char,int);
long long scs_cb_two_ScsEN(scs_cbfn_two_ScsEN f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, ScsEN w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, ScsEN w, char c, int k);
long long scs_ext_two_ScsEN(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsEN v, ScsEN w, char c, int k) { return scs_cf_two_ScsEN(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS12 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a + 2*v.b + 3*v.c) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsS12)(int,int,int,int,int,int,int,ScsS12,char,short,int,double);
long long scs_cb_p7_ScsS12(scs_cbfn_p7_ScsS12 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS12 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS12 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS12 v, char c, short s, int k, double d) { return scs_cf_p7_ScsS12(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b + 3*v.c) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsS12)(int,int,int,int,int,int,int,int,ScsS12,char,short,int,double);
long long scs_cb_p8_ScsS12(scs_cbfn_p8_ScsS12 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, char c, short s, int k, double d) { return scs_cf_p8_ScsS12(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, ScsS12 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 2*v.b + 3*v.c) + 100000000LL*(w.a + 2*w.b + 3*w.c) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsS12)(int,int,int,int,int,int,int,int,ScsS12,ScsS12,char,int);
long long scs_cb_two_ScsS12(scs_cbfn_two_ScsS12 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, ScsS12 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, ScsS12 w, char c, int k);
long long scs_ext_two_ScsS12(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS12 v, ScsS12 w, char c, int k) { return scs_cf_two_ScsS12(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a + 3*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsS16)(int,int,int,int,int,int,int,ScsS16,char,short,int,double);
long long scs_cb_p7_ScsS16(scs_cbfn_p7_ScsS16 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16 v, char c, short s, int k, double d);
long long scs_ext_p7_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16 v, char c, short s, int k, double d) { return scs_cf_p7_ScsS16(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 3*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsS16)(int,int,int,int,int,int,int,int,ScsS16,char,short,int,double);
long long scs_cb_p8_ScsS16(scs_cbfn_p8_ScsS16 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, char c, short s, int k, double d);
long long scs_ext_p8_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, char c, short s, int k, double d) { return scs_cf_p8_ScsS16(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, ScsS16 w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 3*v.b) + 100000000LL*(w.a + 3*w.b) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsS16)(int,int,int,int,int,int,int,int,ScsS16,ScsS16,char,int);
long long scs_cb_two_ScsS16(scs_cbfn_two_ScsS16 f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, ScsS16 w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, ScsS16 w, char c, int k);
long long scs_ext_two_ScsS16(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16 v, ScsS16 w, char c, int k) { return scs_cf_two_ScsS16(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16A v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*(v.a + 3*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsS16A)(int,int,int,int,int,int,int,ScsS16A,char,short,int,double);
long long scs_cb_p7_ScsS16A(scs_cbfn_p7_ScsS16A f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16A v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16A v, char c, short s, int k, double d);
long long scs_ext_p7_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsS16A v, char c, short s, int k, double d) { return scs_cf_p7_ScsS16A(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 3*v.b) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsS16A)(int,int,int,int,int,int,int,int,ScsS16A,char,short,int,double);
long long scs_cb_p8_ScsS16A(scs_cbfn_p8_ScsS16A f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, char c, short s, int k, double d);
long long scs_ext_p8_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, char c, short s, int k, double d) { return scs_cf_p8_ScsS16A(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, ScsS16A w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*(v.a + 3*v.b) + 100000000LL*(w.a + 3*w.b) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsS16A)(int,int,int,int,int,int,int,int,ScsS16A,ScsS16A,char,int);
long long scs_cb_two_ScsS16A(scs_cbfn_two_ScsS16A f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, ScsS16A w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, ScsS16A w, char c, int k);
long long scs_ext_two_ScsS16A(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsS16A v, ScsS16A w, char c, int k) { return scs_cf_two_ScsS16A(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }

long long scs_p7_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsHFA v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 1000LL*((long long)(v.a*2.0 + v.b*3.0)) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p7_ScsHFA)(int,int,int,int,int,int,int,ScsHFA,char,short,int,double);
long long scs_cb_p7_ScsHFA(scs_cbfn_p7_ScsHFA f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsHFA v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
extern long long scs_cf_p7_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsHFA v, char c, short s, int k, double d);
long long scs_ext_p7_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, ScsHFA v, char c, short s, int k, double d) { return scs_cf_p7_ScsHFA(a0, a1, a2, a3, a4, a5, a6, v, c, s, k, d); }
long long scs_p8_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, char c, short s, int k, double d) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*((long long)(v.a*2.0 + v.b*3.0)) + 1000000LL*c + 100000000LL*s + 10000000000LL*k + (long long)(d*2.0); }
typedef long long (*scs_cbfn_p8_ScsHFA)(int,int,int,int,int,int,int,int,ScsHFA,char,short,int,double);
long long scs_cb_p8_ScsHFA(scs_cbfn_p8_ScsHFA f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, char c, short s, int k, double d) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
extern long long scs_cf_p8_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, char c, short s, int k, double d);
long long scs_ext_p8_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, char c, short s, int k, double d) { return scs_cf_p8_ScsHFA(a0, a1, a2, a3, a4, a5, a6, a7, v, c, s, k, d); }
long long scs_two_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, ScsHFA w, char c, int k) { return 1*a0 + 2*a1 + 3*a2 + 4*a3 + 5*a4 + 6*a5 + 7*a6 + 8*a7 + 1000LL*((long long)(v.a*2.0 + v.b*3.0)) + 100000000LL*((long long)(w.a*2.0 + w.b*3.0)) + 100000000000000LL*c + k; }
typedef long long (*scs_cbfn_two_ScsHFA)(int,int,int,int,int,int,int,int,ScsHFA,ScsHFA,char,int);
long long scs_cb_two_ScsHFA(scs_cbfn_two_ScsHFA f, int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, ScsHFA w, char c, int k) { return f(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }
extern long long scs_cf_two_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, ScsHFA w, char c, int k);
long long scs_ext_two_ScsHFA(int a0, int a1, int a2, int a3, int a4, int a5, int a6, int a7, ScsHFA v, ScsHFA w, char c, int k) { return scs_cf_two_ScsHFA(a0, a1, a2, a3, a4, a5, a6, a7, v, w, c, k); }


