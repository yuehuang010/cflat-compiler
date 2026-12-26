#pragma once
#include <csetjmp>

namespace closrun
{
    inline void throwIf(int code) { if (code != 0) throw code; }
    inline int caught(void (*run)())
    {
        try { run(); }
        catch (int code) { return code; }
        return 0;
    }
#ifndef _WIN32
    inline std::jmp_buf target;
    inline int landed(void (*run)()) { if (setjmp(target)) return 1; run(); return 0; }
    inline void jump() { std::longjmp(target, 1); }
#endif
}
