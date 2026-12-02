// Hosted EKA2: GCC's part of the compiler prefix, force-included before gcce/gcce.h (which includes symcpp.h itself)
// in the GCC builds (arm64 ILP32, htest --arch a64). gcce.h writes EXPORT_C / IMPORT_C / NONSHARABLE_CLASS / __NORETURN__
// as __declspec(...), which GCC on ELF rejects; clang takes them with -fdeclspec. Mapped to attributes or nothing.
#ifndef __HOSTED_GCC_PREFIX_H__
#define __HOSTED_GCC_PREFIX_H__
#define __declspec(x) __hosted_declspec_##x
#define __hosted_declspec_noreturn __attribute__((noreturn))
#define __hosted_declspec_dllexport
#define __hosted_declspec_dllimport
#define __hosted_declspec_notshared
#define __hosted_declspec_naked __attribute__((naked))
#endif
