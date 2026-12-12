#pragma once
// UTSHADOW: defines the templates cpp_interop_opaque_fwd.hpp only declares; reached through
// cpp_interop_opaque_late_def.hpp, a later import group.
template<class T> struct UtsAb { T v; int get() const { return (int)v + 1; } };
typedef UtsAb<int> UtsAbI;
inline UtsAbI uts_ab_make() { UtsAbI u; u.v = 9; return u; }
template<class T> struct UtsSp { T v; int get() const { return (int)v * 2; } };
inline UtsSp<int> uts_sp_make() { UtsSp<int> u; u.v = 6; return u; }
