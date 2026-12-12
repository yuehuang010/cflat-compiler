// Conversion-operator classes passed through CFlat function values (Lambda, function<>, bare
// function): one operator long, one operator int, a tied short/double pair, unsigned/long, a template.
#pragma once

struct LamIl { operator long() const { return 2; } };
struct LamIntLike { operator int() const { return 17; } };
struct LamShortDouble { operator short() const { return 3; } operator double() const { return 4.0; } };
struct LamUnsignedLong { operator unsigned() const { return 20; } operator long() const { return 21; } };
struct LamTemplate { template <class T> operator T() const { return T(14); } };
