/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * 98pi_fdd.h - the messages of 98Pi Zero2W's FDD Link: the real floppy drives on a FDD Link, used from a PC.
 *
 * The emulator on the PC (98Windrose) opens the USB serial port of the Pi, writes a request and reads the answer.
 * Every message, both ways, is a header followed by `len` bytes. All numbers are little-endian. */
#ifndef PI98_FDD_H
#define PI98_FDD_H

#include <stdint.h>

#define P98_PIPE_NAME		"\\\\.\\pipe\\98pi_fdd"
#define P98_VERSION		1
#define P98_MAGIC0		'9'
#define P98_MAGIC1		'8'
#define P98_MAX_PAYLOAD		(2u * 1024u * 1024u)

/* requests (cmd) */
enum {
	P98_INFO = 0x01,		/* -> p98_info_t */
	P98_READ_TRACK = 0x02,		/* p98_read_req_t -> p98_track_t, sectors, data, raw */
	P98_WRITE_SECTOR = 0x03,	/* p98_write_req_t + data -> (status only) */
	P98_FORMAT_TRACK = 0x04,	/* p98_format_req_t + nsect x p98_chrn_t -> (status only) */
	P98_MOTOR_OFF = 0x05,		/* -> (status only) */
	P98_END = 0x06,			/* the Pi goes back to its own machine (the link ends) */
	P98_MOTOR = 0x07,		/* 1 byte: the machine's motor line (94h bit 3), 1 on / 0 off -> (status only) */
	P98_USB_SD = 0x08		/* -> (status only), then the link ends: the Pi's card goes to the PC as a USB disk
					 * (SD Card Reader Mode) until the PC ejects it. Only with P98_F_SD_READER */
};

/* answer status */
enum {
	P98_OK = 0,
	P98_E_NODRIVE = 1,		/* no such drive */
	P98_E_NODISK = 2,		/* no disk in the drive (no index pulses) */
	P98_E_PROTECT = 3,		/* write protected */
	P98_E_IO = 4,			/* the drive did not do it (seek, or the written data did not read back) */
	P98_E_BADREQ = 5		/* unknown request or wrong length */
};

/* rpm (the speed the drive is set to through pin 2) */
enum { P98_RPM360 = 0, P98_RPM300 = 1 };

#pragma pack(push, 1)
typedef struct {
	uint8_t		magic[2];		/* '9' '8' */
	uint8_t		cmd;
	uint8_t		status;			/* answer: P98_OK / P98_E_*; request: 0 */
	uint32_t	seq;			/* the answer carries the request's */
	uint32_t	len;			/* bytes after the header */
} p98_hdr_t;

typedef struct {
	uint8_t		line;			/* select line of the cable: 0 DS0, 1 DS1, 2 DS2 */
	int8_t		disk_in;		/* 1 yes, 0 no, -1 not known yet */
	uint8_t		write_protected;
	uint8_t		ready;			/* READY (pin 34) + 1: 2 ready, 1 not ready, 0 not known (motor off, coming up) */
	uint32_t	changes;		/* counts disk changes */
} p98_drive_t;

typedef struct {
	uint16_t	version;		/* P98_VERSION */
	uint8_t		ndrives;		/* 0..2 */
	uint8_t		features;		/* P98_F_* (0 on a link without them) */
	p98_drive_t	drive[2];
} p98_info_t;

#define P98_F_SD_READER	0x01		/* P98_USB_SD: the link has a card to show the PC */

#define P98_READ_FRESH	0x01		/* read the disk now, not the cache */
#define P98_READ_RAW	0x02		/* add the raw capture of the first revolution */
#define P98_READ_NOKEEP	0x04		/* the Pi does not keep the track afterwards (a disk image is made of it) */
#define P98_READ_ALT	0x08		/* add what data with a bad CRC read as on other reads (P98_S_ALT) */

typedef struct {
	uint8_t		drive;			/* 0 / 1 */
	uint8_t		cyl;
	uint8_t		head;
	uint8_t		rpm;			/* P98_RPM360 / P98_RPM300 */
	uint8_t		flags;			/* P98_READ_* */
	uint8_t		reserved[3];
} p98_read_req_t;

/* the answer of READ_TRACK: this, then nsec x p98_sector_t, then the data of every sector one after another
 * (data_len bytes each, in the same order), then for each sector with P98_S_ALT (in the same order) a count byte and
 * that many more copies of its data, then raw_len bytes of raw capture */
typedef struct {
	uint16_t	nsec;
	uint16_t	reserved;
	uint32_t	rev_us;			/* one revolution, microseconds */
	uint32_t	cell_ns;		/* the MFM cell the decoder found (500 kbit/s 2HD: about 1000) */
	uint32_t	raw_len;		/* 0 unless P98_READ_RAW */
	uint32_t	raw_hz;			/* raw: samples a second; 1 bit a sample, MSB first, 1 = a flux reversal pulse; starts at the index */
} p98_track_t;

#define P98_S_ID_OK	0x01
#define P98_S_DATA_OK	0x02		/* data field CRC good */
#define P98_S_DELETED	0x04		/* deleted data address mark */
#define P98_S_FM	0x08		/* single density */
#define P98_S_NO_DATA	0x10		/* an ID with no data field */
#define P98_S_ALT	0x20		/* P98_READ_ALT: its data (bad CRC) read differently too; the copies follow the data */

typedef struct {
	uint8_t		c, h, r, n;		/* the ID */
	uint8_t		flags;			/* P98_S_* */
	uint8_t		dam_gap;		/* bytes between the ID and the data mark (255 none) */
	uint16_t	data_len;		/* 128 << (n & 7) */
	uint32_t	pos_us;			/* the ID's sync after the index */
	uint32_t	data_ns;		/* the time the data bytes took (0 not known) */
	uint32_t	data_offset_ns;		/* from the ID's sync to the first data byte (0 not known) */
	uint32_t	byte_ns;		/* one byte of this sector */
} p98_sector_t;

typedef struct {
	uint8_t		drive, cyl, head, rpm;
	uint8_t		c, h, r, n;		/* the sector to write (found on the track by its ID) */
	uint8_t		deleted;		/* 1: deleted data address mark */
	uint8_t		reserved[3];
	uint32_t	data_len;		/* the data follows */
} p98_write_req_t;

typedef struct {
	uint8_t		drive, cyl, head, rpm;
	uint8_t		dd;			/* 1: double density media (250 kbit/s), 0: high density (500 kbit/s) */
	uint8_t		fm;			/* 1: single density (FM) */
	uint8_t		nsect;
	uint8_t		gap3;			/* 0: the usual one for the sector size */
	uint8_t		fill;
	uint8_t		reserved[3];
} p98_format_req_t;

typedef struct {
	uint8_t		c, h, r, n;
} p98_chrn_t;
#pragma pack(pop)

#endif
