// PTRCONST: a C++ `const T*` result passed straight to a CFlat `T*` parameter.
#pragma once
struct PcrPad { int pad = 11; virtual ~PcrPad() = default; };
struct PcrB0 { int b = 2; };
struct PcrF : PcrB0 { int value = 3; };
struct PcrD2 : PcrPad, PcrF { int z = 1; };
inline const PcrD2* pcr_getcd(PcrD2* p) { return p; }
inline const PcrF* pcr_getcf(PcrF* p) { return p; }
