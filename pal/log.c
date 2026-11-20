/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * log.c - diagnostic messages: the machine's (ets_printf) and the board layer's (pal_log). Silent unless built
 * with -DPC98_LOG=ON. */
#include <stdarg.h>
#include <stdio.h>
#include "pal.h"

int ets_printf(const char *fmt, ...)
{
#ifdef PAL_LOG
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vfprintf(stderr, fmt, ap);
	va_end(ap);
	return n;
#else
	(void)fmt;
	return 0;
#endif
}

void pal_log(const char *fmt, ...)
{
#ifdef PAL_LOG
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
#else
	(void)fmt;
#endif
}
