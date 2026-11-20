/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_ext.h - debug routine. */
#ifndef FDD_EXT_H
#define FDD_EXT_H

#ifdef __cplusplus
extern "C" {
#endif

int	fdd_ext_is(const char *name);
int	fdd_ext_mount(int drv, const char *path);
void	fdd_ext_started(void);
void	fdd_ext_tick(void);

#ifdef __cplusplus
}
#endif

#endif
