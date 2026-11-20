/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_arranger.h - the arranger of Symphony: reads what the chips play (score_tap.h) and hands the lines out to the
 * players of an orchestra (sym_sampler.h). See SYMPHONY_DESIGN.md chapter 8. */
#ifndef SYM_ARRANGER_H
#define SYM_ARRANGER_H

#include <score_tap.h>

/* the instruments and articulations of the bank (SYMPHONY_DESIGN.md chapter 5) */
enum { I_VIOLINS, I_VIOLAS, I_CELLI, I_BASSES, I_FLUTE, I_PICCOLO, I_OBOE, I_CLARINET, I_BASSOON, I_HORN, I_TRUMPET,
       I_TROMBONE, I_TUBA, I_HARP, I_GLOCK, I_XYLO, I_TIMPANI, I_SNARE, I_BASSDRUM, I_CLASH, I_SUSP, I_GONG, I_TRIANGLE,
       I_COUNT };
enum { A_SUSTAIN, A_SHORT, A_PIZZ, A_ROLL, A_HIT };

#define SYM_LOOKAHEAD	21		/* records the arranger sees past the present: 61 ms */

void	sym_arranger_reset(void);
/* one record of time: now, and the SYM_LOOKAHEAD records that follow it */
void	sym_arranger_tick(const TapFrame *now, const TapFrame *ahead);
/* a record of time with nothing new from the chips (the machine stands still): what sounds is let go */
void	sym_arranger_idle(void);

#endif
