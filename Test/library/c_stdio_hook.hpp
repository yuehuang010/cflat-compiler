// C++ fixture for test_program.cb: an inline header body calling printf bypasses the CFlat print hook.
#pragma once
#include <cstdio>
inline int cpp_stdio_say() { return std::printf("cpp-stdio\n"); }
