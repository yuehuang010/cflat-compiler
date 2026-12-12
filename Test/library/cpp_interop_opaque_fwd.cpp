#include "cpp_interop_opaque_fwd.hpp"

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
