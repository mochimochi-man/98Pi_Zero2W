/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_phys.h - the real drives of the FDD Link as the machine's FDD1 / FDD2 (fdd_phys.c). */
#ifndef FDD_PHYS_H
#define FDD_PHYS_H

#ifdef __cplusplus
extern "C" {
#endif

#define FDD_PHYS_MARK	":phys/"		/* the name kept in the settings: ":phys/1", ":phys/2" */

int	fdd_phys_init(int simulated);		/* the board looked for (simulated: fdd_hw_sim); 1 = found */
void	fdd_phys_wait_probe(void);		/* until the drives have been looked for */
int	fdd_phys_count(void);			/* real drives found (0 while looking) */
int	fdd_phys_is(const char *name);		/* the name of a real drive: its number 1/2, else 0 */
int	fdd_phys_mount(int drv, int pdrv);	/* machine drive drv (0/1) <- real drive pdrv (1/2); 1 = done */
int	fdd_phys_in_use(int pdrv);		/* the machine drive it is in (0/1), -1 none */
void	fdd_phys_started(void);
void	fdd_phys_tick(void);			/* once a frame: answers that arrived, disk changes */
int	fdd_phys_stalled(void);			/* a command has waited for a real drive too long: the machine's time stops */
void	fdd_phys_menu_opened(void);		/* the disk may be changed while the window is open */
int	fdd_phys_busy(void);			/* writes still on their way to a disk */
void	fdd_phys_stop(void);			/* every write on its disk, the board let go */

#ifdef __cplusplus
}
#endif

#endif
