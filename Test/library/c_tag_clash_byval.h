/* C layout of NF: no forward declares it, and a CFlat struct NF in the importing file shadows it. */
struct NF { double d; double e; };
static inline int nf_byval(struct NF n) { return (int)(n.d * 10 + n.e); }
/* A C function RETURNING the shadowed tag by value: the declaration stays, a call is refused. */
static inline struct NF nf_ret(void) { struct NF r; r.d = 1; r.e = 2; return r; }
/* A C record EMBEDDING the shadowed tag by value: OUT has no layout a CFlat program can use. */
struct OUT { struct NF in; int z; };
/* A const-qualified by-value return, an array field, and a record nesting OUT: all refused by name. */
static inline const struct NF cnf_ret(void) { struct NF r; r.d = 3; r.e = 4; return r; }
struct OUTA { struct NF a[2]; int z; };
struct OUT2 { struct OUT o; int w; };
