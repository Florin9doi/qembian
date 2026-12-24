/* host-test shim: QEMU's warn_report on stderr */
#ifndef SHIM_ERROR_REPORT_H
#define SHIM_ERROR_REPORT_H
#include <stdio.h>
#define warn_report(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#endif
