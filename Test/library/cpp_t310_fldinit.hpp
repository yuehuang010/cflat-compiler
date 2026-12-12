#pragma once
// T310 FLDINIT: C++ class types used as CFlat struct field defaults and in constructor ties.
// clang: `IntC c = 5` runs IntC(int); `KP k = 0` takes KP(int*) (was_null 1); a deleted char
// constructor and a private char constructor tie with the long one for an int argument.
namespace t310 {
struct IntC { int v; IntC(int x) : v(x) {} };
struct KP { int was_null; KP(int* p) : was_null(p == nullptr ? 1 : 0) {} };
struct CT { int v; inline static int live = 0; CT(int x) : v(x) { live++; } ~CT() { live--; } };
inline int liveCount() { return CT::live; }
struct DCh { int v; DCh(long x) : v(1) {} DCh(char) = delete; };
struct PRv { int v; PRv(long x) : v(1) {} private: PRv(char) : v(2) {} };
inline int takePRv(PRv value) { return value.v; }
struct HideOk { int v; HideOk(int) : v(33) {} HideOk(long) : v(1) {} private: HideOk(char) : v(2) {} };
inline int takeHideOk(HideOk value) { return value.v; }
struct PTc { int v; PTc(long x) : v(1) {} protected: PTc(char) : v(2) {} };

inline int giCtors = 0;
inline int giDtors = 0;
inline int giLive = 0;
inline void giReset() { giCtors = giDtors = giLive = 0; }
inline int giCtorCount() { return giCtors; }
inline int giDtorCount() { return giDtors; }
inline int giLiveCount() { return giLive; }
struct GiRN {
    int value;
    int* resource;
    GiRN(void* p) : value(p == nullptr ? 17 : 19), resource(new int(1)) {
        ++giCtors;
        ++giLive;
    }
    GiRN(int v) : value(v), resource(new int(1)) { ++giCtors; ++giLive; }
    GiRN(const GiRN& other) : value(other.value), resource(new int(1)) {
        ++giCtors;
        ++giLive;
    }
    ~GiRN() { delete resource; ++giDtors; --giLive; }
};
struct GiCxxHolder { GiRN value = nullptr; };

inline int giPlainCtors = 0;
inline void giPlainReset() { giPlainCtors = 0; }
inline int giPlainCtorCount() { return giPlainCtors; }
struct GiPlainRN {
    int value;
    GiPlainRN(void* p) : value(p == nullptr ? 43 : 47) { ++giPlainCtors; }
    GiPlainRN(int v) : value(v) { ++giPlainCtors; }
};

inline int giStringCtors = 0;
inline int giStringDtors = 0;
inline int giStringLive = 0;
inline void giStringReset() { giStringCtors = giStringDtors = giStringLive = 0; }
inline int giStringCtorCount() { return giStringCtors; }
inline int giStringDtorCount() { return giStringDtors; }
inline int giStringLiveCount() { return giStringLive; }
struct GiStringRN {
    int value;
    int* resource;
    GiStringRN(const char* p) : value(p == nullptr ? 53 : 59), resource(new int(1)) {
        ++giStringCtors;
        ++giStringLive;
    }
    ~GiStringRN() { delete resource; ++giStringDtors; --giStringLive; }
};
}
