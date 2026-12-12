// DELWORD: deleted conversions to pointer targets name the deleted member with its pointer spelling.
struct DpNonTplPtr { operator int*() = delete; };
struct DpConstIntPtr { operator const int*() = delete; };
struct DpIntPtrPtr { operator int**() = delete; };
struct DpConstCharPtrConstPtr { operator const char* const*() = delete; };
struct DpVoidPtr { operator void*() = delete; };
struct DpTplPtr { template <class T> operator T*() = delete; };
struct DpTplPlain { template <class T> operator T() = delete; };
// A live non-template int* conversion beside a deleted pointer template: int* picks the live one.
struct DpLivePtrBeside { template <class T> operator T*() = delete; operator int*() { return nullptr; } };
struct DpDeletedIntPtrPtrWithConstLive { operator int**() = delete; operator int**() const { static int* value; return &value; } };
struct DpDeletedLvalueIntPtrPtrWithRvalueLive { operator int**() & = delete; operator int**() && { static int* value; return &value; } };
struct DpDeletedIntPtrPtrWithConstPointeeLive { operator const int**() { static const int* value; return &value; } operator int**() = delete; };
