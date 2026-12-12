#pragma once
// Unnamed-namespace enums whose names another header also declares (err_cpp_anon_enum_ambiguous.cb).
namespace
{
enum class AnonClashE { A = 1, B = 2 };
enum class AnonClashNs { A = 1, B = 2 };
enum class AnonClashTwin { T = 2 };
enum class AnonClashSolo { S = 6 };
}
inline int anonClashTakeA(AnonClashE e) { return (int)e; }
