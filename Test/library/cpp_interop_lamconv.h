// Conversion-operator classes passed through CFlat function values (Lambda, function<>, bare
// function): one operator long, one operator int, a tied short/double pair, unsigned/long, a template.
#pragma once

struct LamIl { operator long() const { return 2; } };
struct LamIntLike { operator int() const { return 17; } };
struct LamShortDouble { operator short() const { return 3; } operator double() const { return 4.0; } };
struct LamUnsignedLong { operator unsigned() const { return 20; } operator long() const { return 21; } };
struct LamTemplate { template <class T> operator T() const { return T(14); } };
// FVARGCHK: a converting constructor from LamIl; the function-value and interface legs construct it.
struct LamDst { long v = 0; LamDst() = default; LamDst(LamIl i) : v((long)i) {} };
// FVARGCHK: classes a function value cannot convert to a slot (refused), and `operator long*` (accepted).
struct LamNoConv { int x = 0; };
struct LamExo { explicit operator long() const { return 30; } };
struct LamPtrOp { operator long*() const { return nullptr; } };
enum class LamSE { A, B };
enum LamUE { LamU0, LamU1 };
struct LamToUE { operator LamUE() const { return LamU1; } };
struct LamToSE { operator LamSE() const { return LamSE::B; } };
