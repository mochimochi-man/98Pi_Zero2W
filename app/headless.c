/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * headless.c - pc98run: the machine without a screen, a speaker or a keyboard. Runs a number of frames flat out and
 * reports how fast the emulated time went against the real time; writes the last picture and the sound to files and
 * prints a checksum of both, so two builds can be compared bit for bit. For tests, speed measurements and the
 * profile runs of a PGO build - not part of what is installed on the board. */
#include <compiler.h>
#include <pc98.h>
#include <kbd.h>
#include <host.h>
#include <hostfile.h>
#include <devices.h>
#include <video.h>
#include <sound.h>
#include <events.h>
#include <cpulink.h>
#include <stdio.h>
#include <time.h>
#include "util/pcstr.h"
#include "media/drives.h"
#include "pal.h"
#include "cpu/fast16.h"
#include "fdd/fdd_phys.h"
#include "fdd/fdd_hw.h"

#define FM_RATE		22050
#define FM_BLOCK_MS	20
#define FB_W		640
#define FB_H		480

char g_bios_file[40] = "";

static UINT16 s_fb[FB_W * FB_H];
static int s_fixed_date = 1;

/* ---- what the machine asks of the board ---- */
static UINT64 now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (UINT64)t.tv_sec * 1000000u + (UINT64)(t.tv_nsec / 1000);
}

UINT32 host_ms(void)
{
	return (UINT32)(now_us() / 1000);
}

/* what the simulated drives (--physsim) ask of the board layer; here, so that pal/sys.c (its own host_ms) stays out */
void pal_sleep_us(UINT64 us)
{
	struct timespec t;

	t.tv_sec = (time_t)(us / 1000000u);
	t.tv_nsec = (long)(us % 1000000u) * 1000;
	nanosleep(&t, NULL);
}

void pal_thread_setup(pthread_t t, int cpu, int fifo_prio)
{
	(void)t;
	(void)cpu;
	(void)fifo_prio;
}

int host_date(HostDate *d)
{
	if (s_fixed_date) {			/* the same date every run: runs can be compared */
		d->year = 2026; d->month = 11; d->day = 14;
		d->hour = 12; d->minute = 0; d->second = 0;
		return 1;
	}
	return 0;
}

UINT16 *host_frame(int *width, int *height, int *stride)
{
	*width = FB_W;
	*height = FB_H;
	*stride = FB_W * 2;
	return s_fb;
}

UINT8 host_mouse(SINT16 *dx, SINT16 *dy)
{
	*dx = 0;
	*dy = 0;
	return 0xa0;
}

UINT8 host_joypad(void)
{
	return 0xff;
}

void host_fdd_access(UINT8 drv) { (void)drv; }
void host_hdd_access(UINT8 drv) { (void)drv; }
void host_cd_access(void) {}

/* ---- */
static UINT32 fnv(UINT32 h, const void *p, size_t n)
{
	const UINT8 *b = (const UINT8 *)p;

	while (n--) {
		h = (h ^ *b++) * 16777619u;
	}
	return h;
}

/* before the software programs the GDC nothing is composed: show the text VRAM as the firmware does */
static void boot_text(void)
{
	int cx, cy, r, b;

	for (cy = 0; cy < 25; cy++) {
		for (cx = 0; cx < 80; cx++) {
			const UINT8 *glyph = cgrom + 0x80000 + (unsigned)mem[0xa0000 + (cy * 80 + cx) * 2] * 16;

			for (r = 0; r < 16; r++) {
				UINT16 *px = s_fb + (cy * 16 + r) * FB_W + cx * 8;

				for (b = 0; b < 8; b++) {
					px[b] = (glyph[r] & (0x80 >> b)) ? 0xffff : 0x0000;
				}
			}
		}
	}
}

static int write_ppm(const char *name)
{
	FILE *f = fopen(name, "wb");
	int i;

	if (f == NULL) {
		return -1;
	}
	fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
	for (i = 0; i < FB_W * FB_H; i++) {
		const UINT16 c = s_fb[i];
		const UINT8 rgb[3] = { (UINT8)((c >> 11) * 255 / 31), (UINT8)(((c >> 5) & 63) * 255 / 63), (UINT8)((c & 31) * 255 / 31) };

		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
	return 0;
}

static int usage(void)
{
	fputs("pc98run [options]\n"
	      "  --root DIR     the folder the images are in (default .)\n"
	      "  --hdd NAME     hard disk image      --fd0 NAME / --fd1 NAME  floppy images\n"
	      "  --physsim NAME a simulated real drive (98FDD pHAT) holding this raw image, in FDD1\n"
	      "  --cd NAME      CD-ROM image         --bios NAME  BIOS ROM (default: built in)\n"
	      "  --font NAME    font ROM (default: built in)\n"
	      "  --frames N     frames to run (default 600)\n"
	      "  --mul N        CPU clock multiple (default 3)      --cpu N  0 V30, 1 286, 2 286+386 (default 2)\n"
	      "  --draw N       render every Nth frame (default 2, 0 never)\n"
	      "  --key F:C[u]   at frame F press (or with u release) key code C (hex); may be repeated\n"
	      "  --ppm FILE     the last picture     --pcm FILE  the sound (s16 stereo 22050 Hz)\n"
	      "  --ref 1        reference interpreter only (the fast path is never used)\n"
	      "  --cpuhash FILE per frame: hash of main memory (0-9FFFFh) and the CPU state (hex, one line per frame)\n", stderr);
	return 2;
}

typedef struct {
	int	frame;
	UINT	code;
	int	down;
} KeyEv;

int main(int argc, char **argv)
{
	const char *root = ".", *hdd = "", *fd[2] = { "", "" }, *cd = "", *font = "", *ppm = NULL, *pcmname = NULL, *physsim = NULL;
	int frames = 600, mul = 3, cpu = 2, draw = 2, i, total, nkeys = 0, blk;
	KeyEv keys[64];
	FILE *pcmf = NULL, *cpuhf = NULL;
	const char *cpuhname = NULL;
	UINT32 hpic = 2166136261u, hsnd = 2166136261u, prevcyc, hz;
	UINT64 emu_cyc = 0, t0, t1;
	SINT64 owed = 0;
	UINT64 snd_frames = 0;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i], *v = (i + 1 < argc) ? argv[i + 1] : NULL;

		if (v == NULL) return usage();
		if (!strcmp(a, "--root")) root = v;
		else if (!strcmp(a, "--hdd")) hdd = v;
		else if (!strcmp(a, "--fd0")) fd[0] = v;
		else if (!strcmp(a, "--fd1")) fd[1] = v;
		else if (!strcmp(a, "--physsim")) physsim = v;
		else if (!strcmp(a, "--cd")) cd = v;
		else if (!strcmp(a, "--bios")) snprintf(g_bios_file, sizeof(g_bios_file), "%s", v);
		else if (!strcmp(a, "--font")) font = v;
		else if (!strcmp(a, "--frames")) frames = atoi(v);
		else if (!strcmp(a, "--mul")) mul = atoi(v);
		else if (!strcmp(a, "--cpu")) cpu = atoi(v);
		else if (!strcmp(a, "--draw")) draw = atoi(v);
		else if (!strcmp(a, "--ppm")) ppm = v;
		else if (!strcmp(a, "--pcm")) pcmname = v;
		else if (!strcmp(a, "--ref")) g_pc98_fast16_off = atoi(v) != 0;
		else if (!strcmp(a, "--cpuhash")) cpuhname = v;
		else if (!strcmp(a, "--key") && nkeys < NELEMENTS(keys)) {
			char *e;

			keys[nkeys].frame = (int)strtol(v, &e, 10);
			if (*e != ':') return usage();
			keys[nkeys].code = (UINT)strtoul(e + 1, &e, 16);
			keys[nkeys].down = (*e != 'u');
			nkeys++;
		}
		else return usage();
		i++;
	}
	pal_set_root(root);

	/* the machine as the firmware configures it (98TAB5 main.cpp) */
	machine_defaults();
	pcs_copy(g_settings.model, "VX", sizeof(g_settings.model));
	g_settings.gfx_chip = 3;
	g_settings.clock_mul = (UINT)((mul < 1) ? 1 : mul);
	g_settings.ext_mb = 13;
	g_settings.key_repeat = 1;
	g_settings.key_repeat_delay_ms = 500;
	g_settings.key_repeat_rate_ms = 60;
	g_settings.sound_board = SOUND_26K;
	g_settings.sample_rate = FM_RATE;
	g_settings.audio_block_ms = FM_BLOCK_MS;
	g_settings.volume_all = 70;
	g_settings.volume_fm = 100;
	g_settings.volume_ssg = 100;
	blk = FM_RATE * FM_BLOCK_MS / 1000;
	pcs_copy(g_settings.rom_dir, "/", sizeof(g_settings.rom_dir));
	pcs_copy(g_settings.font_file, font[0] ? font : ":builtin/FONT.ROM", sizeof(g_settings.font_file));
	g_settings.fdd_fitted |= 0x03;
	g_settings.fdd_144 = 1;
	pcs_copy(g_settings.hdd_image[0], hdd, sizeof(g_settings.hdd_image[0]));
	pcs_copy(g_settings.cd_image, cd, sizeof(g_settings.cd_image));
	if (cpu == 0) {
		g_settings.dip_switch[2] |= 0x80;
	}
	else {
		g_settings.dip_switch[2] &= (UINT8)~0x80;
	}
	g_cpu.x386.enabled = (cpu == 2);

	hf_init();
	keyunit_init();
	machine_init();
	machine_reset();
	for (i = 0; i < 2; i++) {
		if (fd[i][0]) {
			if (drv_fd_mount(i, fd[i]) == 0) {
				pcs_copy(g_settings.fdd_image[i], fd[i], sizeof(g_settings.fdd_image[i]));
			}
			else {
				fprintf(stderr, "pc98run: cannot mount %s\n", fd[i]);
				return 1;
			}
		}
	}
	if (physsim) {
		if (fdd_hw_sim_insert(0, physsim, 0) != 0 || !fdd_phys_init(1)) {
			fprintf(stderr, "pc98run: cannot simulate a drive with %s\n", physsim);
			return 1;
		}
		fdd_phys_wait_probe();
		fdd_phys_mount(0, 1);
		fdd_phys_started();
	}
	machine_sync_switches();
	if (pcmname) {
		pcmf = fopen(pcmname, "wb");
	}
	if (cpuhname) {
		cpuhf = fopen(cpuhname, "w");
		if (cpuhf == NULL) {
			fprintf(stderr, "pc98run: cannot write %s\n", cpuhname);
			return 1;
		}
	}

	prevcyc = (UINT32)(g_cpu.clocks_done + g_cpu.slice_len - g_cpu.slice_left);
	t0 = now_us();
	for (total = 0; total < frames; total++) {
		UINT32 cyc, dcyc;
		int guard;

		for (i = 0; i < nkeys; i++) {
			if (keys[i].frame == total) {
				keyunit_key(keys[i].code, keys[i].down);
			}
		}
		machine_frame((draw > 0 && (total % draw) == 0) ? TRUE : FALSE);
		if (physsim) {
			fdd_phys_tick();
		}

		hz = g_mach.cpu_clock;
		cyc = (UINT32)(g_cpu.clocks_done + g_cpu.slice_len - g_cpu.slice_left);
		dcyc = cyc - prevcyc;
		prevcyc = cyc;
		if (cpuhf) {
			/* one line per frame: memory hash, then AX CX DX BX SP BP SI DI ES CS SS DS IP FLAGS, the clocks so far,
			 * and the 386 part (upper register halves, FS, GS, FLAGS bits 12-14) */
			const CpuRegCopy *g = &g_cpu.reg;
			const Cpu386Copy *x = &g_cpu.x386;

			fprintf(cpuhf, "%08x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %08x"
			        " %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x\n",
			        (unsigned)fnv(2166136261u, mem, 0xa0000), g->ax, g->cx, g->dx, g->bx, g->sp, g->bp, g->si, g->di,
			        g->es, g->cs, g->ss, g->ds, g->ip, g->flags, (unsigned)cyc,
			        x->hi[0], x->hi[1], x->hi[2], x->hi[3], x->hi[4], x->hi[5], x->hi[6], x->hi[7], x->fs, x->gs, x->flags_hi);
		}
		if (dcyc == 0 || dcyc > hz / 20) {
			dcyc = hz / 60;
		}
		emu_cyc += dcyc;

		/* take the sound at the rate the emulated time owes it */
		owed += (SINT64)dcyc * FM_RATE / hz;
		for (guard = 0; (owed >= blk || snd_pending() >= (UINT)(2 * blk)) && guard < 8; guard++) {
			const SINT32 *pcm = snd_take();
			SINT16 out[2 * FM_RATE * FM_BLOCK_MS / 1000];
			int n;

			if (pcm == NULL) {
				break;
			}
			for (n = 0; n < 2 * blk; n++) {
				const SINT32 s = pcm[n];

				out[n] = (SINT16)((s > 32767) ? 32767 : (s < -32768) ? -32768 : s);
			}
			snd_release(pcm);
			hsnd = fnv(hsnd, out, sizeof(SINT16) * 2 * (size_t)blk);
			snd_frames += (UINT64)blk;
			if (pcmf) {
				fwrite(out, sizeof(SINT16), 2 * (size_t)blk, pcmf);
			}
			owed -= blk;
		}
	}
	t1 = now_us();

	if (g_frames_composed == 0) {
		boot_text();
	}
	hpic = fnv(hpic, s_fb, sizeof(s_fb));
	if (pcmf) {
		fclose(pcmf);
	}
	if (ppm && write_ppm(ppm)) {
		fprintf(stderr, "pc98run: cannot write %s\n", ppm);
	}
	{
		const double emu_s = (double)emu_cyc / (double)g_mach.cpu_clock, real_s = (double)(t1 - t0) / 1e6;

		printf("frames %d  composed %u  emulated %.3f s  real %.3f s  speed x%.2f  (%.1f MHz clock, %.1f M clocks/s)\n",
		       frames, g_frames_composed, emu_s, real_s, emu_s / real_s,
		       (double)g_mach.cpu_clock / 1e6, (double)emu_cyc / real_s / 1e6);
		printf("picture %08x  sound %08x (%llu frames)  ip %04x:%04x\n", (unsigned)hpic, (unsigned)hsnd,
		       (unsigned long long)snd_frames, (unsigned)g_cpu.reg.cs, (unsigned)g_cpu.reg.ip);
	}
	if (cpuhf) {
		fclose(cpuhf);
	}
#ifdef PC98_FAST16_STATS
	pc98_fast16_stats_report(stderr);
#endif
	machine_term();
	hf_term();
	return 0;
}
