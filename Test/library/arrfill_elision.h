typedef struct { int a; double b; } ArrfillElisionCP;
typedef struct { double b; int a; } ArrfillElisionCQ;
typedef struct { ArrfillElisionCP cp; } ArrfillElisionCH;
typedef struct { unsigned a : 3; unsigned b : 5; int c; } ArrfillElisionBF;
typedef union { int i; double d; } ArrfillElisionU;
