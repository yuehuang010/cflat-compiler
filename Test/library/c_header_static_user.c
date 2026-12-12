/* A .c object with its own copy of the header statics (C per-TU rule). */
#include "c_header_static.h"

int hs_c_peek(void) { return hs_cnt; }
int hs_c_bump(void) { hs_cnt += 10; return hs_cnt; }
