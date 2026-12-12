#include "cpp_interop_opaque_fwd.hpp"
#include "cpp_interop_opaque_uts_def.hpp"

struct CxxIncOpaque { int value; };
namespace cxxinc_ns { struct CxxIncNamespaced { int value; }; }
template<> struct CxxIncDeclared<int> { int value; };

CxxIncOpaque* cxxinc_make() { return new CxxIncOpaque{7}; }
CxxIncOpaque* cxxinc_echo(CxxIncOpaque* p) { return p; }
const CxxIncOpaque* cxxinc_const_echo(const CxxIncOpaque* p) { return p; }
int cxxinc_read(const CxxIncOpaque* p) { return p ? p->value : -1; }
void cxxinc_touch(CxxIncOpaque* p) { if (p) p->value += 5; }
void cxxinc_drop(CxxIncOpaque* p) { delete p; }
CxxIncOpaque** cxxinc_make_pp()
{
    static CxxIncOpaque* p = new CxxIncOpaque{23};
    return &p;
}
void cxxinc_touch_pp(CxxIncOpaque** p) { if (p && *p) (*p)->value += 2; }
int cxxinc_pick(CxxIncOpaque* p) { return p ? p->value : -1; }
int cxxinc_pick(const CxxIncOpaque* p) { return p ? p->value : -2; }
int cxxinc_pick(CxxIncOpaque** p) { return p && *p ? (*p)->value : -3; }
int cxxinc_pick(void*) { return -99; }
int cxxinc_pick(const void*) { return -98; }
int cxxinc_pick(void**) { return -97; }
namespace cxxinc_ns {
    CxxIncNamespaced* make() { return new CxxIncNamespaced{31}; }
    void touch(CxxIncNamespaced* p) { if (p) p->value += 4; }
    int pick(CxxIncNamespaced* p) { return p ? p->value : -4; }
    int pick(void*) { return -96; }
    void drop(CxxIncNamespaced* p) { delete p; }
}
CxxIncDeclared<int>* cxxinc_template_make()
{
    static CxxIncDeclared<int> value{41};
    return &value;
}
void cxxinc_template_touch(CxxIncDeclared<int>* p) { if (p) p->value += 3; }
int cxxinc_template_read(const CxxIncDeclared<int>* p) { return p ? p->value : -1; }
int cxxinc_pick(CxxIncDeclared<int>* p) { return p ? p->value : -5; }
CxxIncComplete* cxxinc_complete_make()
{
    static CxxIncComplete value{53};
    return &value;
}
int cxxinc_pick(CxxIncComplete* p) { return p ? p->value : -6; }
std::string* cxxinc_std_make()
{
    static std::string value = "complete";
    return &value;
}
int cxxinc_std_size(std::string* p) { return p ? (int)p->size() : -1; }
int cxxinc_pick(std::string* p) { return p ? (int)p->size() : -7; }

// CxxIncRef stays undefined in this TU: the functions read the bytes behind the reference.
static int cxxinc_ref_slot[2] = {5, 0};
CxxIncRef* cxxinc_ref_make() { return (CxxIncRef*)cxxinc_ref_slot; }
int cxxinc_ref_read(CxxIncRef& r) { return *(int*)&r + 1; }
int cxxinc_ref_cread(const CxxIncRef& r) { return *(const int*)&r + 2; }
int cxxinc_ref_rread(CxxIncRef&& r) { return *(int*)&r + 3; }
CxxIncRef& cxxinc_ref_lref() { return *cxxinc_ref_make(); }

int cxxinc_wout_probe(std::wostream* o) { return o == nullptr ? 41 : 42; }
std::wostream* cxxinc_wout_make()
{
    static char slot[16];
    return reinterpret_cast<std::wostream*>(slot);
}
int cxxinc_win_probe(std::wistream* i) { return i == nullptr ? 44 : 45; }
// CxxIncTern stays undefined in this TU: the functions read the bytes behind the reference.
static int cxxinc_tern_slot[2] = {5, 0};
static int cxxinc_tern_slot2[2] = {7, 0};
CxxIncTern* cxxinc_tern_make() { return (CxxIncTern*)cxxinc_tern_slot; }
CxxIncTern* cxxinc_tern_make2() { return (CxxIncTern*)cxxinc_tern_slot2; }
int cxxinc_tern_id(CxxIncTern& r, CxxIncTern* p) { return &r == p ? 0 : 1; }
int cxxinc_tern_cid(const CxxIncTern& r, CxxIncTern* p) { return &r == p ? 0 : 2; }
void cxxinc_tern_set(CxxIncTern& r) { *(int*)&r = 42; }
int cxxinc_tern_get(CxxIncTern* p) { return *(int*)p; }
CxxIncTern& operator<<(CxxIncTern& r, int) { return r; }
CxxIncTern& operator<<=(CxxIncTern& r, int n) { *(int*)&r <<= n; return r; }

static int cxxinc_shift_slot[2] = {5, 7};
CxxIncShift* cxxinc_shift_make() { return (CxxIncShift*)&cxxinc_shift_slot[0]; }
CxxIncShift* cxxinc_shift_make2() { return (CxxIncShift*)&cxxinc_shift_slot[1]; }
void cxxinc_shift_set(CxxIncShift* p, int value) { if (p) *(int*)p = value; }
int cxxinc_shift_get(CxxIncShift* p) { return p ? *(int*)p : -1; }
int cxxinc_shift_id(CxxIncShift& r, CxxIncShift* p) { return &r == p ? 0 : 1; }
int cxxinc_shift_cid(const CxxIncShift& r, CxxIncShift* p) { return &r == p ? 0 : 2; }
int operator<<(CxxIncShift&, int) { return 9; }
int operator<<(const CxxIncShift&, int) { return 90; }
int operator+(CxxIncShift&, int) { return 11; }
CxxIncShift& operator<<=(CxxIncShift& r, int n) { *(int*)&r <<= n; return r; }
CxxIncShift& operator+=(CxxIncShift& r, int n) { *(int*)&r += n; return r; }
CxxIncShift& operator-=(CxxIncShift& r, int n) { *(int*)&r -= n; return r; }

static int cxxinc_ref_field_slots[2] = {5, 7};
static CxxIncRefFieldHolder cxxinc_ref_field_a{
    *reinterpret_cast<CxxIncRefField*>(&cxxinc_ref_field_slots[0]) };
static CxxIncRefFieldHolder cxxinc_ref_field_b{
    *reinterpret_cast<CxxIncRefField*>(&cxxinc_ref_field_slots[1]) };
static CxxIncConstRefFieldHolder cxxinc_const_ref_field_a{
    *reinterpret_cast<const CxxIncRefField*>(&cxxinc_ref_field_slots[0]) };
CxxIncRefFieldHolder* cxxinc_ref_field_make() { return &cxxinc_ref_field_a; }
CxxIncRefFieldHolder* cxxinc_ref_field_make2() { return &cxxinc_ref_field_b; }
CxxIncRefFieldHolder cxxinc_ref_field_make_value() { return cxxinc_ref_field_a; }
CxxIncConstRefFieldHolder* cxxinc_const_ref_field_make() { return &cxxinc_const_ref_field_a; }
void cxxinc_ref_field_reset() { cxxinc_ref_field_slots[0] = 5; cxxinc_ref_field_slots[1] = 7; }
int cxxinc_ref_field_get(const CxxIncRefField& r) { return *(const int*)&r; }
CxxIncRefField& operator<<=(CxxIncRefField& r, int n) { *(int*)&r <<= n; return r; }
int operator<<(CxxIncRefField& r, int n) { return *(int*)&r + n + 100; }
int operator<<(const CxxIncRefField& r, int n) { return *(const int*)&r + n + 200; }

int uts_ab_read(UtsAbI* p) { return p ? p->v : -1; }
int uts_sp_read(UtsSp<int>* p) { return p ? p->v + 2 : -1; }
int uts_ba_read(UtsBaI* p) { return p ? p->v + 1 : -1; }

// CxxIncAlias stays undefined in this TU: the readers look at the bytes behind the pointer.
static int cxxinc_alias_slot[2] = {13, 27};
CxxIncAlias* cxxinc_alias_make() { return (CxxIncAlias*)&cxxinc_alias_slot[0]; }
CxxIncAlias* cxxinc_alias_make2() { return (CxxIncAlias*)&cxxinc_alias_slot[1]; }
int cxxinc_alias_read(CxxIncAlias& r) { return *(int*)&r; }
int cxxinc_alias_cread(const CxxIncAlias& r) { return *(const int*)&r + 1; }
int cxxinc_alias_ptr(CxxIncAlias* p) { return p ? *(int*)p : -1; }
CxxIncAliasStar* cxxinc_star_make() { return (CxxIncAliasStar*)&cxxinc_alias_slot[0]; }
int operator*(const CxxIncAliasStar& r) { return *(const int*)&r + 100; }
