#pragma once
// A pointee no import ever completes: CFlat sees only the shell, never a body.
struct OpqNeverDefined;
OpqNeverDefined* opq_never_make();
OpqNeverDefined* opq_never_null();
int opq_never_pick(OpqNeverDefined* p);
