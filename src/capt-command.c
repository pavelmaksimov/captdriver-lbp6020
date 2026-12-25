/*
 * Copyright (C) 2013 Alexey Galakhov <agalakhov@gmail.com>
 *
 * Licensed under the GNU General Public License Version 3
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#define _XOPEN_SOURCE   600
#define _POSIX_C_SOURCE 200112L

#include "capt-command.h"

#include "std.h"
#include "word.h"

#include <stdio.h>
#include <stdlib.h>

#include <unistd.h>

#include <cups/cups.h>
#include <cups/sidechannel.h>

static uint8_t capt_iobuf[0x10000];
static size_t  capt_iosize;

static void capt_debug_buf(const char *level, size_t size)
{
	size_t i;
	if (size > capt_iosize)
		size = capt_iosize;
	for (i = 0; i < size; ++i) {
		if (i != 0 && (i % 16) == 0)
			fprintf(stderr, "\n%s: CAPT:", level);
		fprintf(stderr, " %02X", capt_iobuf[i]);
	}
	if (size < capt_iosize)
		fprintf(stderr, "... (%u more)", (unsigned) (capt_iosize - size));
	fprintf(stderr, "\n");
}

static void capt_send_buf(void)
{
	const uint8_t *iopos = capt_iobuf;
	size_t iosize = capt_iosize;

	if (debug) {
		uint16_t cmd = capt_iosize >= 2 ? WORD(capt_iobuf[0], capt_iobuf[1]) : 0;
		fprintf(stderr, "DEBUG: CAPT: send ");
		capt_debug_buf("DEBUG", cmd == CAPT_IC_VIDEO_DATA ? 16 : 128);
	}

	/* Write directly and flush stdout without CUPS_SC_CMD_DRAIN_OUTPUT:
	 * CUPS 2.4.16 usb-libusb has a 1.0s DRAIN_OUTPUT race (OpenPrinting/cups#1461)
	 * when the print pipe empties before the sidechannel request arrives. */
	while (iosize) {
		size_t sendsize = iosize > 4096 ? 4096 : iosize;
		size_t written = fwrite(iopos, 1, sendsize, stdout);
		if (written == 0) {
			fprintf(stderr, "ERROR: CAPT: failed to write %u bytes to backend\n",
				(unsigned) sendsize);
			exit(1);
		}
		iopos += written;
		iosize -= written;
	}
	fflush(stdout);
}

static void capt_recv_buf(size_t offset, size_t expected)
{
	ssize_t size;
	if (offset + expected > sizeof(capt_iobuf)) {
		fprintf(stderr, "ALERT: bug in CAPT driver, input buffer overflow\n");
		exit(1);
	}
	fprintf(stderr, "DEBUG: CAPT: waiting for %u bytes\n", (unsigned) expected);
	size = cupsBackChannelRead((char *) capt_iobuf + offset, expected, 45.0);
	if (size < 0) {
		fprintf(stderr, "ERROR: CAPT: no reply from printer\n");
		exit(1);
	}
	capt_iosize = offset + size;
}

const char *capt_identify(void)
{
	/* Drain any leftover USB bulk-IN bytes from an earlier interrupted job */
	char drain[256];
	while (cupsBackChannelRead(drain, sizeof(drain), 0.05) > 0)
		;

	while (1) {
		cups_sc_status_t status;
		capt_iosize = sizeof(capt_iobuf) - 1;
		status = cupsSideChannelDoRequest(CUPS_SC_CMD_GET_DEVICE_ID,
				(char *) capt_iobuf, (int *) &capt_iosize, 60.0);
		if (status != CUPS_SC_STATUS_OK) {
			fprintf(stderr, "ERROR: CAPT: unable to communicate with printer\n");
			exit(1);
		}
		capt_iobuf[capt_iosize] = '\0';
		fprintf(stderr, "DEBUG: CAPT: printer ID string %s\n", capt_iobuf);
		if (capt_iosize)
			return (const char*) capt_iobuf;
		usleep(50000);
	}
}

static void capt_copy_cmd(uint16_t cmd, const void *buf, size_t size)
{
	if (capt_iosize + 4 + size > sizeof(capt_iobuf)) {
		fprintf(stderr, "ALERT: bug in CAPT driver, output buffer overflow\n");
		exit(1);
	}
	if (buf)
		memcpy(capt_iobuf + capt_iosize + 4, buf, size);
	else
		size = 0;
	capt_iobuf[capt_iosize + 0] = LO(cmd);
	capt_iobuf[capt_iosize + 1] = HI(cmd);
	capt_iobuf[capt_iosize + 2] = LO(size + 4);
	capt_iobuf[capt_iosize + 3] = HI(size + 4);
	capt_iosize += size + 4;
}

void capt_send(uint16_t cmd, const void *buf, size_t size)
{
	capt_iosize = 0;
	capt_copy_cmd(cmd, buf, size);
	capt_send_buf();
}

void capt_sendrecv(uint16_t cmd, const void *buf, size_t size, void *reply, size_t *reply_size)
{
	size_t expected;
	size_t payload_size;

	capt_send(cmd, buf, size);
	if (cmd == CAPT_GET_PRINTER_INFO) {
		ssize_t got = cupsBackChannelRead((char *) capt_iobuf, 6, 4.0);
		if (got < 0) {
			int dlen = 0;
			char drain[256];
			fprintf(stderr, "WARNING: CAPT: GetPrinterInfo timed out (4s), requesting USB SOFT_RESET and retrying\n");
			cupsSideChannelDoRequest(CUPS_SC_CMD_SOFT_RESET, NULL, &dlen, 5.0);
			usleep(400000);
			while (cupsBackChannelRead(drain, sizeof(drain), 0.05) > 0)
				;
			capt_send(cmd, buf, size);
			capt_recv_buf(0, 6);
		} else {
			capt_iosize = (size_t) got;
		}
	} else {
		capt_recv_buf(0, 6);
	}
	if (capt_iosize != 6 || WORD(capt_iobuf[0], capt_iobuf[1]) != cmd) {
		fprintf(stderr, "ERROR: CAPT: bad reply from printer, "
				"expected %02X %02X xx xx xx xx, got", LO(cmd), HI(cmd));
		capt_debug_buf("ERROR", 6);
		exit(1);
	}
	expected = WORD(capt_iobuf[2], capt_iobuf[3]);
	if (expected < 6)
		expected = BCD(capt_iobuf[2], capt_iobuf[3]);

	while (capt_iosize < expected) {
		size_t prev = capt_iosize;
		capt_recv_buf(capt_iosize, expected - capt_iosize);
		if (capt_iosize == prev) {
			fprintf(stderr, "ERROR: CAPT: truncated reply from printer, "
					"expected %u bytes, got %u\n",
					(unsigned) expected, (unsigned) capt_iosize);
			capt_debug_buf("ERROR", capt_iosize);
			exit(1);
		}
	}
	if (capt_iosize != expected) {
		fprintf(stderr, "ERROR: CAPT: bad reply from printer, "
				"expected size %02X %02X, got %02X %02X\n",
				capt_iobuf[2], capt_iobuf[3], LO(capt_iosize), HI(capt_iosize));
		capt_debug_buf("ERROR", capt_iosize);
		exit(1);
	}
	if (debug) {
		fprintf(stderr, "DEBUG: CAPT: recv ");
		capt_debug_buf("DEBUG", capt_iosize);
	}
	payload_size = capt_iosize >= 4 ? capt_iosize - 4 : 0;
	if (reply) {
		size_t copysize = reply_size ? *reply_size : payload_size;
		if (copysize > payload_size)
			copysize = payload_size;
		memcpy(reply, capt_iobuf + 4, copysize);
	}
	if (reply_size)
		*reply_size = payload_size;
}

void capt_multi_begin(uint16_t cmd)
{
	capt_iobuf[0] = LO(cmd);
	capt_iobuf[1] = HI(cmd);
	capt_iosize = 4;
}

void capt_multi_add(uint16_t cmd, const void *buf, size_t size)
{
	capt_copy_cmd(cmd, buf, size);
}

void capt_multi_send(void)
{
	capt_iobuf[2] = LO(capt_iosize);
	capt_iobuf[3] = HI(capt_iosize);
	capt_send_buf();
}

