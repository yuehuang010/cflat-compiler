#pragma once
/* Forward-declared here; the CFlat program also defines struct OpqClash with its own layout. */
struct OpqClash;
typedef struct OpqClash OpqClash;
static inline OpqClash* opq_clash_null(void) { return (OpqClash*)0; }
