// Pointer-valued function-like macros: each becomes an `auto` generic whose result is a pointer.
#define AP_RAW(p)        (p)
#define AP_NXT(p)        ((p) + 1)
#define AP_SEL(c, a, b)  ((c) ? (a) : (b))
#define AP_PICK_NEXT(c, p) ((c) ? (p) + 1 : (p))
