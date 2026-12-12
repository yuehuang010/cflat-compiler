#pragma once

extern int t168KCArray[3];
typedef struct T168KCArrayPair { int x; int y; } T168KCArrayPair;
extern T168KCArrayPair t168KCPairs[2];
int t168KCArrayRead(int index);
int t168KCArrayAt(int values[]);
int t168KCPairSum(T168KCArrayPair values[]);
extern const int t183KCScalar;
extern const int t183KCArray[3];
extern const int* t183KCPtr;
extern int* const t183KCConstPtr;
extern int t183KCMutable;
extern int t183KCSecond;
int t183KCTakeMutable(int* p);
int t183KCTakeConst(const int* p);
/* T348 c-depth: a C global, result or field keeps its exact pointer levels (`int *const *`: only *q). */
extern int t348CN;
extern int* t348CP;
extern int* const* t348CQ;
extern int* const* const t348CQTop;
extern int** const t348CQOuter;
extern const int** t348CQLow;
struct T348CHold { int* p; int* const* pc; };
extern struct T348CHold t348CH;
extern const struct T348CHold t348CCH;
int* const* t348CRet(void);
/* T348 r2: a C record's const field is shallow, as in C: `int* const p` leaves *p writable. */
struct T348CConstField { int* const p; int k; };
extern struct T348CConstField t348CF;
struct T348CIn { int* q; };
struct T348COut { const struct T348CIn in; const int k; };
extern struct T348COut t348COut;

/* c10: C header globals, results and fields carry the const of their native CFlat spelling. */
typedef const char* T10_PCSTR;
struct T10RS { const int a; int b; };
struct T10FS { const int arr[2]; const char* const nm; T10_PCSTR pc; struct { const int x; int y; } in; };
union T10UC { const int k; int m; };
extern const char t10KStr[6];
extern const int* t10KPArr[2];
extern struct T10RS t10RS;
extern struct T10FS t10FS;
extern T10_PCSTR t10Pc;
const char* t10Name(void);
T10_PCSTR t10Name2(void);
const int* t10Ip(void);
const char** t10Pp(void);
int t10TakeMut(char* s);
int t10TakeConst(const char* s);

struct C13PS { int x; int y; };
struct C13PS* c13PSResult(void);
const struct C13PS* c13ConstPSResult(void);
typedef struct C13PS* C13PSP;
C13PSP c13TypedefPSResult(void);
typedef struct { int x; int y; } C13Anon;
C13Anon* c13AnonResult(void);
union C13U { int x; int y; };
union C13U* c13UnionResult(void);
struct C13Opaque;
struct C13Opaque* c13OpaqueResult(void);

/* c14: C function pointers keep their result and parameter pointee const. */
typedef const char* (*C14RevFn)(void);
extern const char* (*c14RevFp)(void);
extern C14RevFn c14RevTd;
extern int (*c14TakeFp)(const char* s);
struct C14Ops { const char* (*name)(void); int (*take)(const char* s); };
extern struct C14Ops c14Ops;
int c14CallTake(int (*f)(const char*), const char* s);

/* CARR: an array of const pointers is const at its element level only (C): `*a[i]` writes. */
extern int carrPN;
extern int* const carrPArr[2];
extern const int* const carrCPArr[2];
int carrReadPP(int* const* pp);
/* CARR: arrays of unknown extent (`tzname`-style). cinterop.c defines their storage under asm
   labels, so no import sees an extent: element access and decay only, no length. */
extern int carrIncInts[];
extern char* carrIncNames[];
extern const char* const carrIncCNames[];
extern int* const carrIncCPtrs[];
int carrIncSum(int n);
/* CARR: cinterop.c's definition `int carrIncDone[3]` completes this, as in one C translation unit. */
extern int carrIncDone[];
/* CARR: the later redeclaration completes the array within the header itself. */
extern int carrIncRe[];
extern int carrIncRe[3];
