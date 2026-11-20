/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sys.c - time, threads and memory. */
#include <compiler.h>
#include <host.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include "pal.h"

UINT64 pal_now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (UINT64)t.tv_sec * 1000000u + (UINT64)(t.tv_nsec / 1000);
}

void pal_sleep_us(UINT64 us)
{
	struct timespec t;

	t.tv_sec = (time_t)(us / 1000000u);
	t.tv_nsec = (long)(us % 1000000u) * 1000;
	clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL);
}

UINT32 host_ms(void)
{
	return (UINT32)(pal_now_us() / 1000);
}

/* the board has no clock of its own: the machine starts from 1980-01-01 unless the system time was set */
int host_date(HostDate *d)
{
	const time_t now = time(NULL);
	struct tm lt;

	if (now < 946684800 || localtime_r(&now, &lt) == NULL) {	/* before 2000: never set */
		return 0;
	}
	d->year = (UINT16)(lt.tm_year + 1900);
	d->month = (UINT8)(lt.tm_mon + 1);
	d->day = (UINT8)lt.tm_mday;
	d->hour = (UINT8)lt.tm_hour;
	d->minute = (UINT8)lt.tm_min;
	d->second = (UINT8)lt.tm_sec;
	return 1;
}

void pal_thread_setup(pthread_t t, int cpu, int fifo_prio)
{
	if (cpu >= 0 && cpu < (int)sysconf(_SC_NPROCESSORS_CONF)) {
		cpu_set_t set;

		CPU_ZERO(&set);
		CPU_SET(cpu, &set);
		pthread_setaffinity_np(t, sizeof(set), &set);
	}
	if (fifo_prio > 0) {
		struct sched_param sp;

		sp.sched_priority = fifo_prio;
		pthread_setschedparam(t, SCHED_FIFO, &sp);
	}
}

void pal_lock_memory(void)
{
	mlockall(MCL_CURRENT | MCL_FUTURE);
}

void *pal_alloc_huge(size_t size)
{
	const size_t huge = 2u << 20, len = (size + huge - 1) & ~(huge - 1);
	void *p = NULL;

	if (posix_memalign(&p, huge, len)) {
		return NULL;
	}
	madvise(p, len, MADV_HUGEPAGE);
	memset(p, 0, len);
	return p;
}
