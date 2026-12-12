#pragma once

struct CxxIncLate;
struct CxxIncNoSig;

// UTSHADOW: only declares the template cpp_interop_opaque_fwd.hpp defines.
template<class T> struct UtsBa;
typedef UtsBa<int> UtsBaI;
int uts_ba_read(UtsBaI* p);
