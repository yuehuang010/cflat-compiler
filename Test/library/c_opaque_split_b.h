#pragma once
#include "c_opaque_split_a.h"

struct OpqSplit { int value; };
static inline OpqSplit* opq_split_arr(void)
{
    static OpqSplit values[2] = {{17}, {19}};
    return values;
}
