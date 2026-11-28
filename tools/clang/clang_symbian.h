// Copied from the owner's ~/work/symbian-clang/clang_symbian.h (the clang app pipeline proven on a real N95);
// used by tools/clang/symbian-clang.sh as the preinclude in place of the SDK's gcce.h.
// clang_symbian.h — Preinclude for building Symbian C++ with clang
// Replaces gcce.h (GCC-E preinclude) with clang-compatible definitions.
// Usage: clang++ -include clang_symbian.h ...

#ifndef CLANG_SYMBIAN_H
#define CLANG_SYMBIAN_H

#if defined(__PRODUCT_INCLUDE__)
#include __PRODUCT_INCLUDE__
#endif

// stuff from e32def.h

#define __NO_CLASS_CONSTS__
#define __NORETURN__ __attribute__((noreturn))
#define __NORETURN_TERMINATOR()

// On Symbian, IMPORT_C/EXPORT_C mark DLL imports/exports.
// For clang ARM ELF, visibility("default") is the closest equivalent.
// Since Symbian linking is ordinal-based (elf2e32 handles it), these
// don't need to do much — just ensure symbols aren't hidden.
#define IMPORT_C __attribute__((visibility("default")))
#define EXPORT_C __attribute__((visibility("default")))

#define IMPORT_D __attribute__((visibility("default")))
#define EXPORT_D __attribute__((visibility("default")))

#define NONSHARABLE_CLASS(x) class x
#define NONSHARABLE_STRUCT(x) struct x
// Symbian declares operator new/delete with __NO_THROW.
// clang implicitly declares operator new as potentially-throwing.
// Defining __NO_THROW as empty avoids the exception spec mismatch.
#define __NO_THROW
#define __THROW(t) throw (t)
#define TEMPLATE_SPECIALIZATION template<>
#ifndef __int64
#define __int64  long long
#endif
#define __VALUE_IN_REGS__
#define	I64LIT(x)	x##LL
#define	UI64LIT(x)	x##ULL
#define __SOFTFP

// __TText from e32cmn.h
#ifdef __cplusplus
typedef wchar_t __TText;
#define __wchar_t_defined
#else
typedef unsigned short __TText;
#endif
#define __TText_defined

// __NAKED__ from cpudefs.h
#define __NAKED__ __attribute__((naked))
#define ____ONLY_USE_NAKED_IN_CIA____ __attribute__((naked))
#define __WEAK__  __attribute__((weak))

// Int64 and Uint64
typedef long long Int64;
typedef unsigned long long Uint64;

// va_list support
#ifdef __cplusplus
    namespace std { extern "C" {
#endif
    typedef __builtin_va_list va_list;
#ifdef __cplusplus
	} }
    using ::std::va_list;
#endif

#define va_start(ap, parmN) __builtin_va_start(ap, parmN)
#define va_arg(ap, type)    __builtin_va_arg(ap, type)
#define va_end(ap)          __builtin_va_end(ap)

#define VA_LIST va_list
#define _VA_LIST_DEFINED
#define __VA_LIST_defined

#define VA_START(ap,pn) va_start(ap, pn)
#define VA_ARG(ap,type) va_arg(ap,type)
#define VA_END(ap)      va_end(ap)
#define _STDARG_H

typedef va_list __e32_va_list;
#define _STDARG_E_H

#ifndef __EABI__
#define __EABI__
#endif

#ifndef __EABI_CTORS__
#define __EABI_CTORS__
#endif

// Operator new/delete — Symbian declares these in e32cmn.h with __NO_THROW.
// We pre-declare them here to prevent clang's implicit throwing declarations
// from conflicting. __OPERATOR_NEW_DECLARED__ prevents e32cmn.h from
// redeclaring them again.
#ifdef __cplusplus
#ifndef __SYMBIAN_STDCPP_SUPPORT__

namespace std {
	struct nothrow_t { };
	extern const nothrow_t nothrow;
}

#ifndef __OPERATOR_NEW_DECLARED__
#define __OPERATOR_NEW_DECLARED__

// Use size_t to match clang's built-in operator new signature
void* operator new(__SIZE_TYPE__ aSize) __NO_THROW;
void* operator new[](__SIZE_TYPE__ aSize) __NO_THROW;
void* operator new(__SIZE_TYPE__ aSize, __SIZE_TYPE__ anExtraSize) __NO_THROW;
void operator delete(void* aPtr) __NO_THROW;
void operator delete[](void* aPtr) __NO_THROW;
#endif

#if (__cplusplus >= 201402L)
inline void operator delete(void* aPtr, __SIZE_TYPE__) noexcept {::operator delete(aPtr);}
#endif

void* operator new(__SIZE_TYPE__ aSize, const std::nothrow_t& aNoThrow) __NO_THROW;
void* operator new[](__SIZE_TYPE__ aSize, const std::nothrow_t& aNoThrow) __NO_THROW;
void operator delete(void* aPtr, const std::nothrow_t& aNoThrow) __NO_THROW;
void operator delete[](void* aPtr, const std::nothrow_t& aNoThrow) __NO_THROW;

#endif // __SYMBIAN_STDCPP_SUPPORT__
#endif // __cplusplus

// Exception handling support
#ifdef __cplusplus
#define	__EH_FRAME_ADDRESS(reg,offset)	FRAME ADDRESS reg, offset
#define __EH_FRAME_PUSH2(reg1,reg2) FRAME PUSH {reg1, reg2}
#define __EH_FRAME_SAVE1(reg,offset) FRAME SAVE {reg}, offset
#endif

#endif // CLANG_SYMBIAN_H
