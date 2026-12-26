#pragma once
#include <vector>
// Pointer-sink fixtures for the T*&& prvalue legs in test_cpp_interop_template.cb: a `new` or
// ternary pointer handed to a `T*&&` / `T* const&` overload set must reach the callee as the
// pointer value, and an explicit `move` of an owner must leave its source null.
struct PnCK {
    int k;
    static inline int live = 0;
    PnCK(int x) : k(x) { ++live; }
    ~PnCK() { --live; }
};
template<class T> struct PnBag {
    T items[8];
    int n = 0;
    void push(const T& x) { items[n++] = x; }
    void push(T&& x) { items[n++] = x; }
    T get(int i) const { return items[i]; }
};
struct PnAcc {
    int* last = nullptr;
    PnAcc& operator+=(int*&& p) { last = p; return *this; }
    PnAcc& operator+=(int* const& p) { last = p; return *this; }
};
struct PnSt {
    static inline int* g = nullptr;
    static inline int rv = 0;   // calls that took the T*&& overload
    static inline int cv = 0;   // calls that took the T* const& overload
    static void put(int*&& p) { g = p; ++rv; }
    static void put(int* const& p) { g = p; ++cv; }
};
inline int* pnGv = nullptr;
inline void pnFo(int*&& p) { pnGv = p; }
inline void pnFo(int* const& p) { pnGv = p; }
inline int pnRk(PnCK*&& p) { return p->k; }

// Forwarding sinks: `move` of an owner into `U&&` must take the value and null the source,
// exactly as at a direct `T*&&` sink.
struct PnFwd {
    PnCK* kept = nullptr;
    PnCK* kept2 = nullptr;
    template<class U> void fwd(U&& u) { kept = static_cast<U&&>(u); }
    template<class U> void outer(U&& u) { fwd(static_cast<U&&>(u)); }
    template<class U> void take(U&& u) { kept = u; u = nullptr; }
    template<class U> PnFwd& operator<<(U&& u) { kept = static_cast<U&&>(u); return *this; }
    template<class U> void operator+=(U&& u) { kept = static_cast<U&&>(u); }
    template<class U> void operator()(U&& u) { kept = static_cast<U&&>(u); }
};
struct PnOp {
    PnCK* kept = nullptr;
    PnOp& operator<<(PnCK*&& p) { kept = p; return *this; }
    void operator+(PnCK*&& p) { kept = p; }
};
struct PnFwCtor {
    PnCK* m;
    template<class U> explicit PnFwCtor(U&& u) : m(u) {}
};
template<class U> PnCK* pnFree(U&& u) { return u; }
inline void pnOne(PnCK**& out, PnCK* p) { *out++ = p; }
inline void pnOne(PnCK**&, int) {}
template<class... A> void pnPack(PnCK** out, A&&... a) { (pnOne(out, a), ...); }
inline void pnDel(PnCK* p) { delete p; }

// The selected overload is `const U&` while a sibling takes `&&`: it only reads, so `move p`
// leaves the source an owner.
struct PnConstPtr {
    PnCK* const p;
    explicit PnConstPtr(PnCK* q) : p(q) {}
    PnCK* get() const { return p; }
};
struct PnRead {
    int seen = 0;
    template<class U> void sr(const U& u) { seen = u->k; }
    template<class U> void sr(std::vector<U>&&) { seen = -1; }
};
template<class U> int pnRead(const U& u) { return u->k; }
template<class U> int pnRead(std::vector<U>&&) { return -1; }
struct PnReadCtor {
    int seen;
    template<class U> explicit PnReadCtor(const U& u) : seen(u->k) {}
};
