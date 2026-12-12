#ifndef C_TAG_SAME_A_H
#define C_TAG_SAME_A_H
/* Identical layout under two different headers: accepted (c_tag_same_b.h). */
struct CTagSame { int a; int b; };
/* Identical enum definition under two headers: accepted. */
enum CTagSameE { CTSE_X = 1, CTSE_Y = 2 };
/* Reordered enumerators, same names and values: accepted (clang c23). */
enum CTagSameR { CTSR_P = 1, CTSR_Q = 2 };
#endif
