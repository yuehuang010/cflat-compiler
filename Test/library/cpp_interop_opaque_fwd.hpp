#pragma once
#include <string>

struct IS;
IS* is_ptr();
template<class T> struct NDX;
NDX<int>* nd_ptr();

struct CxxIncOpaque;
CxxIncOpaque* cxxinc_make();
CxxIncOpaque* cxxinc_echo(CxxIncOpaque*);
const CxxIncOpaque* cxxinc_const_echo(const CxxIncOpaque*);
int cxxinc_read(const CxxIncOpaque*);
void cxxinc_touch(CxxIncOpaque*);
void cxxinc_drop(CxxIncOpaque*);
CxxIncOpaque** cxxinc_make_pp();
void cxxinc_touch_pp(CxxIncOpaque**);
int cxxinc_pick(CxxIncOpaque*);
int cxxinc_pick(const CxxIncOpaque*);
int cxxinc_pick(CxxIncOpaque**);
int cxxinc_pick(void*);
int cxxinc_pick(const void*);
int cxxinc_pick(void**);

namespace cxxinc_ns {
    struct CxxIncNamespaced;
    CxxIncNamespaced* make();
    void touch(CxxIncNamespaced*);
    int pick(CxxIncNamespaced*);
    int pick(void*);
    void drop(CxxIncNamespaced*);
}

template<class T> struct CxxIncDeclared;
template<> struct CxxIncDeclared<int>;
CxxIncDeclared<int>* cxxinc_template_make();
void cxxinc_template_touch(CxxIncDeclared<int>*);
int cxxinc_template_read(const CxxIncDeclared<int>*);
int cxxinc_pick(CxxIncDeclared<int>*);

struct CxxIncComplete;
CxxIncComplete* cxxinc_complete_make();
struct CxxIncComplete { int value; };
int cxxinc_pick(CxxIncComplete*);

std::string* cxxinc_std_make();
int cxxinc_std_size(std::string*);
int cxxinc_pick(std::string*);

// REFERENCE binds a pointee of an incomplete class: no copy is made, so clang accepts every form.
struct CxxIncRef;
CxxIncRef* cxxinc_ref_make();
int cxxinc_ref_read(CxxIncRef&);
int cxxinc_ref_cread(const CxxIncRef&);
int cxxinc_ref_rread(CxxIncRef&&);
CxxIncRef& cxxinc_ref_lref();
int cxxinc_ref_byval(CxxIncRef);
// SRREF: a static whose parameter is a reference to an incomplete class registers like a free function.
struct CxxIncStatic {
    static int lref(CxxIncRef& r) { return 61; }
    static int cref(const CxxIncRef& r) { return 62; }
    static int rref(CxxIncRef&& r) { return 63; }
    static int mixed(int x, const CxxIncRef& r) { return 64 + x; }
    static int ptr(CxxIncRef* r) { return 65; }
};
namespace cxxinc_sref {
struct Stat { static int cref(const CxxIncRef& r) { return 66; } };
}
// The refused by-value member ties only the overload clang selects: (&&, int) beats both (clang 20).
struct CxxIncStaticPick { static int f(CxxIncRef v, long x); static int f(CxxIncRef&& r, long x) { return 19; }
                          static int f(CxxIncRef&& r, int x) { return 20; } };
// IOSFWD: <iosfwd> only DECLARES the wide stream specializations; no import here defines them.
#include <iosfwd>
int cxxinc_wout_probe(std::wostream* o);
std::wostream* cxxinc_wout_make();
int cxxinc_win_probe(std::wistream* i);

// A `?:` of two lvalues of an incomplete class names the selected object, and a declared operator on
// the class binds its lvalue operand (clang accepts each form).
struct CxxIncTern;
CxxIncTern* cxxinc_tern_make();
CxxIncTern* cxxinc_tern_make2();
int cxxinc_tern_id(CxxIncTern&, CxxIncTern*);
int cxxinc_tern_cid(const CxxIncTern&, CxxIncTern*);
void cxxinc_tern_set(CxxIncTern&);
int cxxinc_tern_get(CxxIncTern*);
CxxIncTern& operator<<(CxxIncTern&, int);
CxxIncTern& operator<<=(CxxIncTern&, int);

// INCSHIFT: these operators use an incomplete lvalue returned by a compound assignment.
struct CxxIncShift;
CxxIncShift* cxxinc_shift_make();
CxxIncShift* cxxinc_shift_make2();
void cxxinc_shift_set(CxxIncShift*, int);
int cxxinc_shift_get(CxxIncShift*);
int cxxinc_shift_id(CxxIncShift&, CxxIncShift*);
int cxxinc_shift_cid(const CxxIncShift&, CxxIncShift*);
int cxxinc_shift_byval(CxxIncShift);
int operator<<(CxxIncShift&, int);
int operator<<(const CxxIncShift&, int);
int operator+(CxxIncShift&, int);
CxxIncShift& operator<<=(CxxIncShift&, int);
CxxIncShift& operator+=(CxxIncShift&, int);
CxxIncShift& operator-=(CxxIncShift&, int);

// INCREF2: reference data members keep the referent address for opaque classes.
struct CxxIncRefField;
struct CxxIncRefFieldHolder { CxxIncRefField& r; };
struct CxxIncConstRefFieldHolder { const CxxIncRefField& r; };
CxxIncRefFieldHolder* cxxinc_ref_field_make();
CxxIncRefFieldHolder* cxxinc_ref_field_make2();
CxxIncRefFieldHolder cxxinc_ref_field_make_value();
CxxIncConstRefFieldHolder* cxxinc_const_ref_field_make();
void cxxinc_ref_field_reset();
int cxxinc_ref_field_get(const CxxIncRefField&);
CxxIncRefField& operator<<=(CxxIncRefField&, int);
int operator<<(CxxIncRefField&, int);
int operator<<(const CxxIncRefField&, int);

// UTSHADOW: declared-only templates (one under a typedef) that the later
// cpp_interop_opaque_late_def.hpp group defines; that group's definition completes these shells.
template<class T> struct UtsAb;
typedef UtsAb<int> UtsAbI;
int uts_ab_read(UtsAbI* p);
template<class T> struct UtsSp;
int uts_sp_read(UtsSp<int>* p);
template<class T> struct ND;
// UTSHADOW: defined here; the later cpp_interop_opaque_late_fwd.hpp group only declares it.
template<class T> struct UtsBa { T v; int get() const { return (int)v + 3; } };
typedef UtsBa<int> UtsBaI;
inline UtsBaI uts_ba_make() { UtsBaI u; u.v = 7; return u; }

// ALIASINC: an incomplete (never defined by CFlat) class reached through an alias-returning function.
struct CxxIncAlias;
CxxIncAlias* cxxinc_alias_make();
CxxIncAlias* cxxinc_alias_make2();
int cxxinc_alias_read(CxxIncAlias&);
int cxxinc_alias_cread(const CxxIncAlias&);
int cxxinc_alias_ptr(CxxIncAlias*);
struct CxxIncAliasStar;
CxxIncAliasStar* cxxinc_star_make();
int operator*(const CxxIncAliasStar&);
