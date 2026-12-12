#pragma once
// Named declarations sharing spellings with cpp_anon_enum_clash_a.hpp.
enum class AnonClashE { A = 10, B = 20 };
enum class AnonClashOnlyB { V = 3 };
namespace AnonClashNs { inline int A = 30; inline int C = 31; }
inline int anonClashTakeB(AnonClashE e) { return (int)e; }
