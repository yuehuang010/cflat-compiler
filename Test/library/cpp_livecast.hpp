#pragma once
namespace livecast {
inline int valuePP = 401;
inline int valuePPAlt = 402;
inline const int valueCPP = 403;
inline int valueMid = 404;
inline int valueVoid = 405;
inline int* ppSlot = &valuePP;
inline int* ppSlotAlt = &valuePPAlt;
inline const int* constPPslot = &valueCPP;
inline int* const midSlot = &valueMid;
inline void* voidSlot = &valueVoid;
inline void** voidPPSlot = &voidSlot;
using Mid = int* const*;
using ConstPP = const int**;
inline int takeIntPP(int** p) { return p == &ppSlot ? 401 : p == &ppSlotAlt ? 402 : -1; }
inline int takeConstIntPP(const int** p) { return p == &constPPslot ? 403 : -1; }
inline int takeMid(int* const* p) { return p == &midSlot ? 404 : p == &ppSlot ? 401 : -1; }
inline int takeVoid(void* p) { return p == &valueVoid ? 405 : -1; }
inline int takeVoidFromPP(void* p) { return p == &ppSlot ? 413 : -1; }
inline int takeVoidFromConstPP(void* p) { return p == &constPPslot ? 414 : -1; }
inline int takeVoidPP(void** p) { return p == voidPPSlot ? 406 : -1; }
inline int takeIntP(int* p) { return p == &valuePP ? 407 : -1; }
struct LivePP { operator int**() { return &ppSlot; } };
struct LiveConstPP { operator const int**() { return &constPPslot; } };
struct LiveCP { operator const int*() { return &valuePP; } };
struct LiveMid { operator int* const*() { return &midSlot; } };
struct LiveVoid { operator void*() { return &valueVoid; } };
struct LiveVoidPP { operator void**() { return voidPPSlot; } };
struct LiveP { operator int*() { return &valuePP; } };
struct RefBoth {
    operator int**() & { return &ppSlot; }
    operator int**() && { return &ppSlotAlt; }
};
struct RefL { operator int**() & { return &ppSlot; } };
struct RefR { operator int**() && { return &ppSlotAlt; } };
inline RefBoth makeRefBoth() { return {}; }
inline RefL makeRefL() { return {}; }
inline RefR makeRefR() { return {}; }
struct MixMid {
    operator int**() { return &ppSlot; }
    operator int* const*() { return &midSlot; }
};
struct BothVoidPP {
    operator int**() { return &ppSlot; }
    operator void*() { return &valueVoid; }
};
inline int chooseBoth(int** p) { return p == &ppSlot ? 411 : -1; }
inline int chooseBoth(void* p) { return p == &valueVoid ? 412 : -1; }
struct ExplicitPP { explicit operator int**() { return &ppSlot; } };
}
namespace livecast {
inline const char* cstrSlot = "hi";
struct PtrOp { operator int*() const { return &valuePP; } };
struct CharOp { operator const char*() const { return cstrSlot; } };
struct ExplOp { explicit operator int*() const { return &valuePP; } };
inline int takeVoidOv(void* p) { return p == &valuePP ? 421 : -1; }
inline int takeVoidOv(const void* p) { return p == &valuePP ? 422 : -1; }
inline int takeConstVoidStr(const void* p) { return p == cstrSlot ? 423 : -1; }
}
