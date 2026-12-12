#pragma once
#include "c_opaque_struct.h"

struct OpqOther { int value; };
static inline OpqOther* opq_other_make(void)
{
    static OpqOther values[2] = {{8}, {13}};
    return values;
}
