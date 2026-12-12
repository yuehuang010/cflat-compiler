#pragma once
#include <string>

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
// IOSFWD: <iosfwd> only DECLARES the wide stream specializations; no import here defines them.
#include <iosfwd>
int cxxinc_wout_probe(std::wostream* o);
std::wostream* cxxinc_wout_make();
int cxxinc_win_probe(std::wistream* i);
