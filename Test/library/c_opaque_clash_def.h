#pragma once
/* A C definition of the same tag with a different layout: CFlat's struct keeps its own. */
struct OpqClash { double d; double e; };
static inline int opq_clash_size(void) { return (int)sizeof(struct OpqClash); }
