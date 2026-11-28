/* Wrapper, not a copy: the SDK's biditext.h is included unchanged (#include_next). Its line 12,
 * `enum CGraphicsContext::TTextAlign;`, is an MSVC/GCC-ism clang rejects with no flag to relax it. Here its
 * three includes run first (as biditext.h itself would), then a one-shot macro turns that line into
 * `enum SyBidiFwd {}; typedef CGraphicsContext::TTextAlign;` (a warning) and undefines itself through
 * _Pragma("pop_macro") while expanding, so every later CGraphicsContext is the class again.
 * Used by tools/clang/symbian-clang.sh (-I before the SDK). */
#ifndef SY_BIDITEXT_SHIM
#define SY_BIDITEXT_SHIM
#include <e32std.h>
#include <gdi.h>
#include <bidi.h>
#pragma push_macro("CGraphicsContext")
#define CGraphicsContext SyBidiFwd {}; _Pragma("pop_macro(\"CGraphicsContext\")") typedef CGraphicsContext
#include_next <biditext.h>
#ifdef CGraphicsContext
#error biditext.h shim: CGraphicsContext macro still defined (the SDK header changed?)
#endif
#endif
