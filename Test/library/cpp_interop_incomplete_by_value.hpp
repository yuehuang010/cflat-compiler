#pragma once

struct IS;
IS* is_ptr();
int is_byval(IS value);
IS make_is();

struct ISMethod { int take(IS value); };
struct ISCtor { ISCtor(IS value); };
struct ISCtor2 { ISCtor2(IS value); ISCtor2(int x) : v(x) {} int v; };

template<class T> struct IsTemplate;
template<> struct IsTemplate<int>;
int template_byval(IsTemplate<int> value);

int ovl(IS value);
inline int ovl(int x) { return x + 1; }
int ovl2(int a, IS value);
inline int ovl2(int a, int b) { return a + b; }
struct ISOverloadMethod { int take(IS value); inline int take(int x) { return x; } int pad; };
namespace ovl_ns {
int ov(IS value);
inline int ov(int x) { return x + 2; }
}
struct TieCtor { TieCtor(IS value); TieCtor(const IS& r); int k = 7; };
int tie_const(IS value);
int tie_const(const IS& r);
int tie_ref(IS value);
int tie_ref(IS& r);
int tie_rref(IS value);
int tie_rref(IS&& r);
int tie_two(IS value, int x);
int tie_two(const IS& r, int x);
int tie_wide(IS value, const IS& o);
int tie_wide(const IS& r, const IS& o);
int tie_default(IS value, int x = 0);
int tie_default(const IS& r);
struct TieLitCtor { TieLitCtor(IS value, int x); TieLitCtor(const IS& r, int x) {} int k = 7; };
struct constant_t { int v = 0; };
int tie_named(IS value, constant_t& t);
int tie_named(const IS& r, constant_t& t);
struct TieStatic { static int sg(IS value); static int sg(const IS& r) { return 19; } };
struct ISStatic { static int sh(IS value); };
struct TieStaticRref { static int sz(IS value); static int sz(IS&& r) { return 3; } };
template<class T> struct TieStaticT { static int sg(IS value); static int sg(const IS& r) { return 19; } };
struct TieLong { static int f(IS value, long x); static int f(const IS& r, long x) { return 1; } };
struct TieShort { static int f(IS value, int x); static int f(const IS& r, int x) { return 2; } };
struct TieDefault { static int f(IS value, int x = 0); static int f(const IS& r) { return 3; } };
struct TieMixed { static int f(IS value); int f(const IS& r) { return 4; } };
struct TieConst { static int f(const IS value); static int f(const IS& r) { return 5; } };
struct TieTwo { static int f(IS value, IS w); static int f(const IS& r, const IS& s) { return 12; } };
int tie_cv(const IS value);
int tie_cv(const IS& r);

inline IS* fftie_is_ptr() { alignas(16) static unsigned char storage[16]; return reinterpret_cast<IS*>(storage); }
int fftie_accept(IS value, long x);
inline int fftie_accept(const IS& value, int x) { return 70; }
struct FftieStaticAccept {
    static int f(IS value, long x);
    static int f(const IS& value, int x) { return 72; }
};
struct FftieMethodAccept {
    int f(IS value, long x);
    int f(const IS& value, int x) { return 74; }
};
struct FftieMethodConstAccept {
    int f(IS value, int x) const;
    int f(const IS& value, int x) { return 75; }
};
struct FftieMethodRefAccept {
    int f(IS value, int x) &&;
    int f(const IS& value, int x) & { return 77; }
};
int fftie_free_better(IS value, int x);
inline int fftie_free_better(const IS& value, long x) { return 30; }
int fftie_free_ptr(IS value, const char* text);
inline int fftie_free_ptr(const IS& value, const char* text) { return 36; }
struct FftieStatic {
    static int better(IS value, int x);
    static int better(const IS& value, long x) { return 40; }
    static int ptr(IS value, const char* text);
    static int ptr(const IS& value, const char* text) { return 46; }
};
struct FftieMethod {
    int better(IS value, int x);
    int better(const IS& value, long x) { return 50; }
    int ptr(IS value, const char* text);
    int ptr(const IS& value, const char* text) { return 56; }
};
