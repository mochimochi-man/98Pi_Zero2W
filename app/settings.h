/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * settings.h - what the menu chooses, kept in 98pi_zero2w.cfg (settings.c). Names, as the 98TAB5 kept them:
 *   biosfile fontfile hdd fdd0 fdd1 cd      file names ("" = none / the built-in one)
 *   cpumode    0 V30, 1 80286, 2 80286 + 386 instructions
 *   clkbase8   1 = the 8 MHz machine          multiple   CPU clock multiple
 *   scaler     picture size                   line200    200-line graphics: 0 dark, 1 doubled, 2 interpolated
 *   soundfx    0 Original, 2 Hall, 3 Synthesizer, 4 Orchestra
 *   volume     0-100                          lamps      drive lamps
 *   mousespeed the machine's mouse: movement times 0 0.25, 1 0.5, 2 0.75, 3 1, 4 1.5 */
#ifndef SETTINGS_H
#define SETTINGS_H

#ifdef __cplusplus
extern "C" {
#endif

void	settings_load(void);
void	settings_save(void);
int	settings_has(const char *name);
const char *settings_get(const char *name, const char *otherwise);
int	settings_get_int(const char *name, int otherwise, int min, int max);
void	settings_set(const char *name, const char *value);
void	settings_set_int(const char *name, int value);

#ifdef __cplusplus
}
#endif

#endif
