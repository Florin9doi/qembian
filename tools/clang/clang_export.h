/* Clang on arm-none-eabi ignores Symbian's __declspec(dllexport); map the Symbian export macros to
 * GCC visibility and build with -fvisibility=hidden, so the export set matches the GCCE build. */
#undef EXPORT_C
#undef EXPORT_D
#undef IMPORT_C
#undef IMPORT_D
#define EXPORT_C __attribute__((__visibility__("default")))
#define EXPORT_D __attribute__((__visibility__("default")))
#define IMPORT_C
#define IMPORT_D
