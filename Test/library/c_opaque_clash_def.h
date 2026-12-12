#pragma once
/* A C definition of the same tag with a different layout: CFlat's struct keeps its own. */
struct OpqClash { double d; double e; };
static inline int opq_clash_size(void) { return (int)sizeof(struct OpqClash); }
/* No forward declares this tag anywhere: a CFlat struct of the same name still keeps its layout. */
struct OpqNoFwd { double d; double e; };
static inline int opq_nofwd_size(void) { return (int)sizeof(struct OpqNoFwd); }
/* An anonymous typedef named like a CFlat struct is a typedef name, not a tag: its C layout stays. */
typedef struct { double d; double e; } TD;
static inline int td_size(void) { return (int)sizeof(TD); }
/* A C typedef NAMING a tag a CFlat struct shadows: CFlat code reads NFT as the CFlat struct NF. */
struct NF { double d; double e; };
typedef struct NF NFT;
/* WITH a forward, a C record embedding NFW and a by-value NFW parameter keep master behaviour. */
struct NFW;
struct NFW { double d; double e; };
struct OUTW { struct NFW in; int z; };
static inline struct OUTW* outw_get(void) { static struct OUTW o = {{1.5, 2.5}, 77}; return &o; }
static inline int nfw_byval(struct NFW n) { (void)n; return 41; }
