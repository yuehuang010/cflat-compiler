#pragma once
#include "cpp_interop_pushnew.hpp"
// Constructor fixtures for the UPTRCTOR legs in test_cpp_interop_template.cb: `move p` into a C++
// `T*` parameter of a constructor consumes p, as a method call does. CmRead keeps its pointer in
// cmKept so the leg frees it.
inline PnCK* cmKept = nullptr;
struct CmOwn { PnCK* p = nullptr; CmOwn(PnCK* q) : p(q) {} CmOwn(CmOwn&& o) noexcept : p(o.p) { o.p = nullptr; } CmOwn& operator=(CmOwn&& o) noexcept { delete p; p = o.p; o.p = nullptr; return *this; } ~CmOwn() { delete p; } CmOwn(const CmOwn&) = delete; CmOwn& operator=(const CmOwn&) = delete; };
struct CmRR { PnCK* p = nullptr; CmRR(PnCK*&& q) : p(q) {} CmRR(CmRR&& o) noexcept : p(o.p) { o.p = nullptr; } CmRR& operator=(CmRR&& o) noexcept { delete p; p = o.p; o.p = nullptr; return *this; } ~CmRR() { delete p; } CmRR(const CmRR&) = delete; CmRR& operator=(const CmRR&) = delete; };
struct CmCst { PnCK* p = nullptr; CmCst(PnCK* const q) : p(q) {} CmCst(CmCst&& o) noexcept : p(o.p) { o.p = nullptr; } CmCst& operator=(CmCst&& o) noexcept { delete p; p = o.p; o.p = nullptr; return *this; } ~CmCst() { delete p; } CmCst(const CmCst&) = delete; CmCst& operator=(const CmCst&) = delete; };
struct CmEx { PnCK* p = nullptr; explicit CmEx(PnCK* q) : p(q) {} CmEx(CmEx&& o) noexcept : p(o.p) { o.p = nullptr; } CmEx& operator=(CmEx&& o) noexcept { delete p; p = o.p; o.p = nullptr; return *this; } ~CmEx() { delete p; } CmEx(const CmEx&) = delete; CmEx& operator=(const CmEx&) = delete; };
struct CmPk { int tag = 0; PnCK* p = nullptr; CmPk(int t, PnCK* q) : tag(t), p(q) {} CmPk(CmPk&& o) noexcept : tag(o.tag), p(o.p) { o.p = nullptr; } CmPk& operator=(CmPk&& o) noexcept { delete p; tag = o.tag; p = o.p; o.p = nullptr; return *this; } ~CmPk() { delete p; } CmPk(const CmPk&) = delete; CmPk& operator=(const CmPk&) = delete; };
struct CmDef { int add = 0; PnCK* p = nullptr; CmDef(PnCK* q, int a = 0) : add(a), p(q) {} CmDef(CmDef&& o) noexcept : add(o.add), p(o.p) { o.p = nullptr; } CmDef& operator=(CmDef&& o) noexcept { delete p; add = o.add; p = o.p; o.p = nullptr; return *this; } ~CmDef() { delete p; } CmDef(const CmDef&) = delete; CmDef& operator=(const CmDef&) = delete; };
struct CmRead { int v = 0; CmRead(PnCK* q) : v(q->k) { cmKept = q; } };
struct CmA0 { static inline int alive = 0; int id = 0; CmA0(int i) : id(i) { ++alive; } virtual ~CmA0() { --alive; } };
struct CmB0 : CmA0 { CmB0(int i) : CmA0(i) {} };
struct CmOwnA { CmA0* p = nullptr; CmOwnA(CmA0* q) : p(q) {} CmOwnA(CmOwnA&& o) noexcept : p(o.p) { o.p = nullptr; } CmOwnA& operator=(CmOwnA&& o) noexcept { delete p; p = o.p; o.p = nullptr; return *this; } ~CmOwnA() { delete p; } CmOwnA(const CmOwnA&) = delete; CmOwnA& operator=(const CmOwnA&) = delete; };
struct CmBase { PnCK* p = nullptr; CmBase(PnCK* q) : p(q) {} CmBase(CmBase&& o) noexcept : p(o.p) { o.p = nullptr; } CmBase& operator=(CmBase&& o) noexcept { delete p; p = o.p; o.p = nullptr; return *this; } virtual ~CmBase() { delete p; } CmBase(const CmBase&) = delete; CmBase& operator=(const CmBase&) = delete; };
struct CmDer : CmBase { using CmBase::CmBase; };
struct CmRd { int v = 0; CmRd(PnCK* q) : v(q->k) {} };
struct CmRRd { int v = 0; CmRRd(PnCK*&& q) : v(q->k) {} };
