/*
 * Copyright (C) 2013 Alexey Galakhov <agalakhov@gmail.com>
 * Copyright (C) 2016 Alexei Gordeev <KP1533TM2@gmail.com>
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

#include "std.h"
#include "word.h"
#include "capt-command.h"
#include "capt-status.h"
#include "generic-ops.h"
#include "hiscoa-common.h"
#include "hiscoa-compress.h"
#include "paper.h"
#include "printer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

uint16_t job;

struct printer_gpio_s {
	const uint8_t (*init);
	const uint8_t (*blink);
};

struct lbp2900_ops_s {
	struct printer_ops_s ops;
	struct printer_gpio_s gpio;

	const struct capt_status_s * (*get_status) (void);
	void (*wait_ready) (void);
};

static const uint8_t magicbuf_0[] = {
	0x00, 0x00, 0x1E, 0x00, 0x00, 0x00, 0x00, 0x00
};

static const uint8_t magicbuf_2[] = {
	0xEE, 0xDB, 0xEA, 0xAD, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

/* Linux GoOnline payload: 8 bytes only (Windows uses 16) — protocol §2.12 */
static const uint8_t magicbuf_linux_online[] = {
	0xEE, 0xDB, 0xEA, 0xAD, 0x00, 0x00, 0x00, 0x00
};

static const uint8_t lbp2900_gpio_blink[] = {
	0x00, 0x00, 0x01, 0x02, 0x01, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x01, 0x00,
};

static const uint8_t lbp2900_gpio_init[] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00,
};

static const uint8_t lbp3000_job_init[] = {
	0x00, 0x00,
};

static const uint8_t lbp3010_gpio_blink[] = {
        /* led */ 0x31, 0x00, 0x00, /* S6 */ 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, /* S7 */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t lbp3010_gpio_init[] = {
        /* led */ 0x13, 0x00, 0x00, /* S6 */ 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, /* S7 */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t lbp6000_job_init[] = {
        0x01, 0x00,
};

static const struct capt_status_s *lbp2900_get_status(const struct printer_ops_s *ops)
{
	const struct lbp2900_ops_s *lops = container_of(ops, struct lbp2900_ops_s, ops);
	return lops->get_status();
}

static void lbp2900_wait_ready(const struct printer_ops_s *ops)
{
	const struct lbp2900_ops_s *lops = container_of(ops, struct lbp2900_ops_s, ops);
	lops->wait_ready();
}

static void check_cancel(struct printer_state_s *state)
{
	if (capt_cancel_requested) {
		capt_cancel_requested = 0;
		fprintf(stderr, "WARNING: CAPT: cancel signal received, cleaning up job %u\n", job);
		if (state && state->ops && state->ops->cancel_cleanup)
			state->ops->cancel_cleanup(state);
		exit(1);
	}
}

static void log_xstatus_milestone(const char *tag, const struct capt_status_s *s)
{
	fprintf(stderr, "WARNING: CAPT: [%s] Bas=0x%04x Buf=%u Aux=0x%02x Cnt=0x%02x Pap=0x%02x Eng=0x%04x Pages=%u/%u/%u/%u (recv=%u) Job=%u\n",
		tag, s->status[0], CAPT_BUFLEVEL_SLOTS(s->buf_level),
		s->aux, s->xstat_cnt, s->xstat_pap, s->xstat_eng,
		s->page_decoding, s->page_printing, s->page_out, s->page_completed,
		s->page_received, s->capt_job);
}

static uint8_t send_job_start_capt3_for_job(uint16_t job_id, uint8_t fg, uint16_t page, bool zero_time)
{
	uint8_t buf[72];
	uint8_t reply[8] = { 0 };
	size_t rsize = sizeof(reply);

	memset(buf, 0, sizeof(buf));
	buf[4]  = LO(page);
	buf[5]  = HI(page);
	buf[16] = fg;
	buf[17] = 0x01; /* NumberUp */
	buf[18] = LO(job_id);
	buf[19] = HI(job_id);

	if (!zero_time) {
		time_t rawtime = time(NULL);
		const struct tm *tm = localtime(&rawtime);
		int16_t tz = (int16_t)(timezone / 60);
		uint16_t year = (uint16_t)(tm->tm_year + 1900);
		uint8_t month = (uint8_t)(tm->tm_mon + 1);

		buf[20] = (uint8_t)(tz & 0xFF);
		buf[21] = (uint8_t)((tz >> 8) & 0xFF);
		buf[22] = (uint8_t)(tz & 0xFF);
		buf[23] = (uint8_t)((tz >> 8) & 0xFF);
		buf[24] = LO(year);
		buf[25] = HI(year);
		buf[26] = month;
		buf[27] = (uint8_t)tm->tm_mday;
		buf[28] = (uint8_t)tm->tm_hour;
		buf[29] = (uint8_t)tm->tm_min;
		buf[30] = (uint8_t)tm->tm_sec;
		buf[31] = (tm->tm_isdst > 0) ? 0x03 : 0x02;
	}

	capt_sendrecv(CAPT_SET_JOB_INFO2, buf, sizeof(buf), reply, &rsize);
	if (rsize >= 1 && (reply[0] & 0x80)) {
		fprintf(stderr, "WARNING: CAPT: SetJobInfo2(job=%u flag=%u page=%u) reply[0]=0x%02x\n",
			job_id, fg, page, reply[0]);
	}
	return (rsize >= 1) ? reply[0] : 0;
}

static uint8_t send_job_start_capt3(uint8_t fg, uint16_t page)
{
	return send_job_start_capt3_for_job(job, fg, page, false);
}
/*
 * Parse GetPrinterInfo reply and store Blk/Buf in printer state.
 *   Blk = bytes 7-8 of the reply body (0-indexed: bytes 6-7), uint16 LE.
 *   Buf = bytes 9-10 of the reply body (0-indexed: bytes 8-9), uint16 LE.
 * LBP3000 defaults: Blk=0xfff0 (65520), Buf=0x0040 (64).
 */
static void capt_get_printer_info(struct printer_state_s *state)
{
	uint8_t buf[32];
	size_t size = sizeof(buf);
	capt_sendrecv(CAPT_GET_PRINTER_INFO, NULL, 0, buf, &size);
	if (size >= 4)
		state->printer_devid = WORD(buf[2], buf[3]);
	if (size >= 10) {
		state->printer_blk = WORD(buf[6], buf[7]);
		state->printer_buf = WORD(buf[8], buf[9]);
		fprintf(stderr, "DEBUG: CAPT: GetPrinterInfo DevID=0x%04x Blk=0x%04x (%u) Buf=0x%04x (%u)\n",
			state->printer_devid,
			state->printer_blk, state->printer_blk,
			state->printer_buf, state->printer_buf);
	} else {
		/* Default values for LBP3000 if reply is too short */
		state->printer_blk = 65520;
		state->printer_buf = 64;
		fprintf(stderr, "DEBUG: CAPT: GetPrinterInfo reply too short (%u), using defaults\n",
			(unsigned)size);
	}
}

static void send_job_start(uint8_t fg)
{
	/* host/user/document name lengths: all zero (no strings appended) */
	uint8_t ml = 0x00;
	uint8_t ul = 0x00;
	uint8_t nl = 0x00;

	time_t rawtime = time(NULL);
	const struct tm *tm = localtime(&rawtime);

	/* TZOffset: protocol uses seconds-west-of-UTC / 60.
	 * `timezone` (from <time.h>) is seconds WEST of UTC (set by localtime()).
	 * For Moscow UTC+3: timezone = -10800 → TZOffset = -180 = 0xFF4C LE.
	 * Both TZOffset (bytes 20-21) and TZOffset2 (bytes 22-23) must be equal. */
	int16_t tz = (int16_t)(timezone / 60);

	/* Year must be 1900 + tm_year (e.g. 2026).
	 * Month must be 1-indexed (1=Jan … 12=Dec). */
	uint16_t year = (uint16_t)(tm->tm_year + 1900);
	uint8_t month = (uint8_t)(tm->tm_mon + 1);

	/* Fixed 72-byte payload per protocol §2.7:
	 * bytes  0- 7: hard-coded zeros (bytes 1-8 in 1-indexed protocol)
	 * bytes  8- 9: HostLen (uint16 LE)
	 * bytes 10-11: UserLen (uint16 LE)
	 * bytes 12-13: JobNameLen (uint16 LE)
	 * bytes 14-15: hard-coded zeros
	 * byte  16: JobFlag
	 * byte  17: NumberUp = 1
	 * bytes 18-19: JobID (uint16 LE)
	 * bytes 20-21: TZOffset (int16 LE)
	 * bytes 22-23: TZOffset2 (same value, int16 LE)
	 * bytes 24-25: Year (uint16 LE)
	 * byte  26: Month (1-indexed)
	 * byte  27: Day
	 * byte  28: Hour
	 * byte  29: Minute
	 * byte  30: Second
	 * byte  31: hard-coded zero (NOT 0x01)
	 * bytes 32-71: hard-coded zeros
	 * Total payload: 72 bytes */
	uint8_t buf[72];
	memset(buf, 0, sizeof(buf));
	buf[8]  = ml;
	buf[10] = ul;
	buf[12] = nl;
	buf[16] = fg;
	buf[17] = 0x01; /* NumberUp */
	buf[18] = LO(job);
	buf[19] = HI(job);
	buf[20] = (uint8_t)(tz & 0xFF);
	buf[21] = (uint8_t)((tz >> 8) & 0xFF);
	buf[22] = (uint8_t)(tz & 0xFF);
	buf[23] = (uint8_t)((tz >> 8) & 0xFF);
	buf[24] = LO(year);
	buf[25] = HI(year);
	buf[26] = month;
	buf[27] = (uint8_t)tm->tm_mday;
	buf[28] = (uint8_t)tm->tm_hour;
	buf[29] = (uint8_t)tm->tm_min;
	buf[30] = (uint8_t)tm->tm_sec;
	/* buf[31] = 0x00 (already zeroed) */

	capt_sendrecv(CAPT_SET_JOB_INFO2, buf, sizeof(buf), NULL, 0);
}

/*
 * ReserveUnit with error recovery (all job prologues).
 *
 * ReserveUnit reply byte 0: if bit 0x80 is set the printer is in an error
 * state (e.g. a stale job from a previous run).  Perform the canonical clear
 * sequence (GoOffline → DiscardData → ClearMisPrint → ClearError → GoOnline)
 * and retry once.  Returns the job ID extracted from buf[2:3].
 */
static uint16_t capt_reserve_unit(struct printer_state_s *state)
{
	uint8_t buf[8];
	size_t size = sizeof(buf);

	capt_sendrecv(CAPT_RESERVE_UNIT, magicbuf_0, ARRAY_SIZE(magicbuf_0), buf, &size);

	if (size >= 1 && (buf[0] & 0x80)) {
		fprintf(stderr, "DEBUG: CAPT: ReserveUnit error flag 0x%02x — clearing and retrying\n",
			buf[0]);

		/* Go offline first if not already offline */
		const struct capt_status_s *status = lbp2900_get_status(state->ops);
		if (!FLAG(status, CAPT_FL_OFFLINE)) {
			capt_sendrecv(CAPT_GO_OFFLINE, lbp3000_job_init, ARRAY_SIZE(lbp3000_job_init), NULL, 0);
			for (int i = 0; i < 50; i++) {
				status = lbp2900_get_status(state->ops);
				if (FLAG(status, CAPT_FL_OFFLINE))
					break;
				usleep(100000);
			}
		}
		capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);
		capt_sendrecv(CAPT_CLEAR_MIS_PRINT, NULL, 0, NULL, 0);
		capt_sendrecv(CAPT_CLEAR_ERROR, NULL, 0, NULL, 0);
		if (state->ops->is_capt3)
			capt_sendrecv(CAPT_GO_ONLINE, magicbuf_2, ARRAY_SIZE(magicbuf_2), NULL, 0);
		else
			capt_sendrecv(CAPT_GO_ONLINE, magicbuf_linux_online, ARRAY_SIZE(magicbuf_linux_online), NULL, 0);
		lbp2900_wait_ready(state->ops);

		/* Retry */
		size = sizeof(buf);
		capt_sendrecv(CAPT_RESERVE_UNIT, magicbuf_0, ARRAY_SIZE(magicbuf_0), buf, &size);
		if (size >= 1 && (buf[0] & 0x80)) {
			fprintf(stderr, "ERROR: CAPT: ReserveUnit failed (0x%02x) after error recovery — aborting\n",
				buf[0]);
			exit(1);
		}
	}

	return (size >= 4) ? WORD(buf[2], buf[3]) : 0;
}

static void __attribute__((unused)) lbp2900_job_prologue(struct printer_state_s *state)
{
	capt_get_printer_info(state);
	//sleep(1);
	capt_init_status();
	lbp2900_get_status(state->ops);

	capt_sendrecv(CAPT_START_0, NULL, 0, NULL, 0);
	job = capt_reserve_unit(state);

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp3010_gpio_init, ARRAY_SIZE(lbp3010_gpio_init), NULL, 0);
	lbp2900_wait_ready(state->ops);

	send_job_start(1);
	lbp2900_wait_ready(state->ops);
}

static void lbp3000_job_prologue(struct printer_state_s *state)
{
	const struct capt_status_s *status;

	state->sent_job_cont = false;
	state->printer_page_offset = 0;

	capt_get_printer_info(state);
	//sleep(1);
	capt_init_status();
	lbp2900_get_status(state->ops);

	/* Wait for printer to settle at startup: loop GetExtendedStatus + GetInputStatus
	 * until NEED_INPUT_STATUS (Bas1 & 0x02) clears (protocol §3.1 startup §9.1) */
	for (int i = 0; i < 50; i++) {
		status = lbp2900_get_status(state->ops);
		if (!FLAG(status, CAPT_FL_NEED_INPUT_STATUS))
			break;
		capt_sendrecv(CAPT_GET_INPUT_STATUS, NULL, 0, NULL, 0);
		usleep(200000);
	}

	job = capt_reserve_unit(state);

	capt_sendrecv(CAPT_SET_POWER_DOWN, lbp6000_job_init, ARRAY_SIZE(lbp6000_job_init), NULL, 0);
	status = lbp2900_get_status(state->ops);
	if (FLAG(status, CAPT_FL_NOTREADY)) {
		for (int i = 0; i < 50; i++) {
			status = lbp2900_get_status(state->ops);
			if (!FLAG(status, CAPT_FL_NOTREADY))
				break;
			usleep(100000);
		}
		/* GetExtendedStatus to confirm offline (protocol §2 §7: Bas=0x10) */
		capt_get_xstatus_only();
	}

	send_job_start(CAPT_JOBFLAG_START);

	/* Only go offline if printer is currently online (protocol §3.1 §9.4).
	 * Read GetBasicStatus and check the OFFLINE bit; skip GoOffline if
	 * the printer is already offline and go directly to the clear sequence. */
	status = lbp2900_get_status(state->ops);
	if (!(FLAG(status, CAPT_FL_OFFLINE))) {
		capt_sendrecv(CAPT_GO_OFFLINE, lbp3000_job_init, ARRAY_SIZE(lbp3000_job_init), NULL, 0);
		/* Poll GetBasicStatus until OFFLINE bit is set (protocol §3.1 §9.4) */
		for (int i = 0; i < 50; i++) {
			status = lbp2900_get_status(state->ops);
			if (FLAG(status, CAPT_FL_OFFLINE))
				break;
			usleep(100000);
		}
		/* GetExtendedStatus to confirm offline (protocol §2 §7: Bas=0x10) */
		capt_get_xstatus_only();
	}

	/* Linux canonical clear order: DiscardData → ClearMisPrint → ClearError → GoOnline
	 * (protocol §3.1.1 Linux order, §9 note 18) */
	capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);
	capt_sendrecv(CAPT_CLEAR_MIS_PRINT, NULL, 0, NULL, 0);
	capt_sendrecv(CAPT_CLEAR_ERROR, NULL, 0, NULL, 0);
	/* GoOnline: 8-byte Linux payload with ee db ea ad magic (protocol §2.12) */
	capt_sendrecv(CAPT_GO_ONLINE, magicbuf_linux_online, ARRAY_SIZE(magicbuf_linux_online), NULL, 0);

	lbp2900_wait_ready(state->ops);
	/* GetExtendedStatus: confirm Start=0,Printing=0,Shipped=0,Printed=0 (protocol §2) */
	capt_get_xstatus_only();
	/* GetBasicStatus: final check after GoOnline (protocol §2) */
	lbp2900_get_status(state->ops);
}

static void lbp3010_job_prologue(struct printer_state_s *state)
{
	capt_get_printer_info(state);
	//sleep(1);
	capt_init_status();
	lbp2900_get_status(state->ops);

	capt_sendrecv(CAPT_START_0, NULL, 0, NULL, 0);
	job = capt_reserve_unit(state);

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp3010_gpio_init, ARRAY_SIZE(lbp3010_gpio_init), NULL, 0);
	lbp2900_wait_ready(state->ops);

	send_job_start(1);
	lbp2900_wait_ready(state->ops);
}

static bool capt_wait_capt3_ready_ex(struct printer_state_s *state, bool allow_cancel, int max_iters)
{
	for (int i = 0; i < max_iters; ++i) {
		if (allow_cancel)
			check_cancel(state);
		const struct capt_status_s *s = lbp2900_get_status(state->ops);
		if (!FLAG(s, CAPT_FL_ERROR) && !FLAG(s, CAPT_FL_CMD_BUSY))
			return true;
		usleep(100000);
	}
	return false;
}

static void capt_wait_capt3_ready(struct printer_state_s *state)
{
	(void)capt_wait_capt3_ready_ex(state, true, 200);
}

static bool capt3_reserve_unit_raw(uint16_t req_job, uint8_t *reply0, uint16_t *assigned_job)
{
	uint8_t cmd_buf[8] = { LO(req_job), HI(req_job), 0x1E, 0x00, 0x00, 0x00, 0x00, 0x00 };
	uint8_t buf[8] = { 0 };
	size_t size = sizeof(buf);

	capt_sendrecv(CAPT_RESERVE_UNIT, cmd_buf, sizeof(cmd_buf), buf, &size);
	uint8_t r0 = (size >= 1) ? buf[0] : 0;
	uint16_t jid = (size >= 4) ? WORD(buf[2], buf[3]) : 0;
	if (reply0)
		*reply0 = r0;
	if (assigned_job)
		*assigned_job = jid;
	return (size >= 1) && !(r0 & 0x80);
}

static void capt3_wait_reserved(struct printer_state_s *state)
{
	for (int i = 0; i < 20; ++i) {
		check_cancel(state);
		const struct capt_status_s *status = lbp2900_get_status(state->ops);
		if ((status->status[0] & (CAPT_FL_PRINTER_FREE_BIT | CAPT_FL_UNIT_FREE_BIT)) == 0)
			break;
		usleep(100000);
	}
}

static bool capt3_release_unit(struct printer_state_s *state, uint16_t job_id, bool allow_cancel)
{
	uint8_t jbuf[2] = { LO(job_id), HI(job_id) };
	uint8_t reply[8] = { 0 };
	size_t rsize = sizeof(reply);

	capt_sendrecv(CAPT_RELEASE_UNIT, jbuf, sizeof(jbuf), reply, &rsize);
	uint8_t r0 = (rsize >= 1) ? reply[0] : 0;

	if (rsize >= 1 && (r0 & 0x80) && r0 != 0x88) {
		fprintf(stderr, "WARNING: CAPT: ReleaseUnit(job=%u) reply[0]=0x%02x — waiting ready and retrying\n",
			job_id, r0);
		capt_wait_capt3_ready_ex(state, allow_cancel, 10);
		rsize = sizeof(reply);
		capt_sendrecv(CAPT_RELEASE_UNIT, jbuf, sizeof(jbuf), reply, &rsize);
		r0 = (rsize >= 1) ? reply[0] : 0;
	}

	if (rsize >= 1 && (r0 & 0x80)) {
		fprintf(stderr, "WARNING: CAPT: ReleaseUnit(job=%u) failed reply[0]=0x%02x\n",
			job_id, r0);
	}

	for (int i = 0; i < 20; ++i) {
		if (allow_cancel)
			check_cancel(state);
		const struct capt_status_s *status = lbp2900_get_status(state->ops);
		if (status->status[0] & CAPT_FL_PRINTER_FREE_BIT)
			return !(rsize >= 1 && (r0 & 0x80));
		usleep(100000);
	}

	fprintf(stderr, "WARNING: CAPT: ReleaseUnit(job=%u) timed out waiting for PRINTER_FREE\n", job_id);
	return false;
}

static void capt3_close_and_release(struct printer_state_s *state, uint8_t job_flag,
		uint16_t page_count, bool allow_cancel)
{
	uint16_t active_job = job;
	if (active_job == 0)
		return;

	capt_wait_capt3_ready_ex(state, allow_cancel, 50);
	send_job_start_capt3_for_job(active_job, job_flag, page_count, false);
	capt_wait_capt3_ready_ex(state, allow_cancel, 50);
	capt3_release_unit(state, active_job, allow_cancel);
	job = 0;
}

static void capt_capt3_clear_latches(const struct capt_status_s *status)
{
	if (status->aux & CAPT_AUX_CANCEL_REQ)
		capt_sendrecv(CAPT_CLEAR_CANCEL_REQ, NULL, 0, NULL, 0);
	if (status->xstat_eng & CAPT_ENG_CLEANING)
		capt_sendrecv(CAPT_CLEAR_WAIT_CLEANING, NULL, 0, NULL, 0);
}

/*
 * Canon CAPT 3.0 (captmoncnabf C_Port::LeaveSleep 0x080a805c) sleep wakeup:
 *   IMPORTANT: The unit MUST already be reserved via CAPT_RESERVE_UNIT (0xA2A0)
 *   before sending CAPT_SET_POWER_DOWN (0xE0BA {0x01, 0x00})! When unreserved
 *   (Bas & 0x01 == PRINTER_FREE), LBP6020 firmware ignores 0xE0BA and stays in
 *   SLEEP (Eng & 0x8000, Bas & 0x02 == NOTREADY).
 */
static void capt_capt3_leave_sleep(struct printer_state_s *state, const char *tag)
{
	const struct capt_status_s *status = lbp2900_get_status(state->ops);
	if (!(status->xstat_eng & CAPT_ENG_SLEEP))
		return;

	fprintf(stderr, "WARNING: CAPT: [%s] waking printer from sleep (Bas=0x%04x Eng=0x%04x)\n",
		tag, status->status[0], status->xstat_eng);
	capt_sendrecv(CAPT_SET_POWER_DOWN, lbp6000_job_init, ARRAY_SIZE(lbp6000_job_init), NULL, 0);

	for (int i = 0; i < 200; ++i) {
		check_cancel(state);
		usleep(100000);
		status = lbp2900_get_status(state->ops);
		if (!(status->xstat_eng & CAPT_ENG_SLEEP) && !FLAG(status, CAPT_FL_CMD_BUSY))
			break;
		if (i == 50 && (status->xstat_eng & CAPT_ENG_SLEEP)) {
			fprintf(stderr, "WARNING: CAPT: [%s] still asleep after 5s, re-sending SetPowerDown(1,0)\n",
				tag);
			capt_sendrecv(CAPT_SET_POWER_DOWN, lbp6000_job_init, ARRAY_SIZE(lbp6000_job_init), NULL, 0);
		}
	}
	log_xstatus_milestone("capt3_leave_sleep_done", status);
}

/*
 * Canon CAPT 3.0 (captmoncnabf PrintContinuous + DoOnline) purge & online sequence:
 *   1. Wake from SLEEP (Eng & 0x8000) if needed.
 *   2. If online, wait for motor SAFE_TIMER (Aux & 0x80) to settle, send GoOffline(0),
 *      and wait for OFFLINE (Bas & 0x10).
 *   3. Clear latched cancel/cleaning flags, then ClearMisPrint (0xE0A3) ->
 *      ClearError (0xE0A2) -> DiscardData (0xE0A4).
 *   4. Wait until NOTREADY (Bas & 0x02), CMD_BUSY (Bas & 0x04), ERROR (Bas & 0x80),
 *      and SLEEP (Eng & 0x8000) all clear, plus 500ms settle once !SAFE_TIMER.
 *   5. Send GoOnline(0) (0xE0A5, 16-byte magicbuf_2) and wait until OFFLINE (0x10)
 *      and NOTREADY (0x02) clear. NOTE: On CAPT 3.0, bit 0x20 (CAPT_FL_UNINIT1) is
 *      ALWAYS 1 when powered on (online Bas == 0xbc20), so NEVER test UNINIT1!
 */
static void capt_capt3_do_online(struct printer_state_s *state, const char *tag)
{
	capt_capt3_leave_sleep(state, tag);
	const struct capt_status_s *status = lbp2900_get_status(state->ops);
	log_xstatus_milestone(tag, status);

	if (!FLAG(status, CAPT_FL_OFFLINE)) {
		for (int i = 0; i < 50; ++i) {
			check_cancel(state);
			if (!(status->aux & CAPT_AUX_SAFE_TIMER) && !FLAG(status, CAPT_FL_CMD_BUSY))
				break;
			usleep(100000);
			status = lbp2900_get_status(state->ops);
		}
		capt_sendrecv(CAPT_GO_OFFLINE, lbp3000_job_init, ARRAY_SIZE(lbp3000_job_init), NULL, 0);
		for (int i = 0; i < 50; ++i) {
			check_cancel(state);
			status = lbp2900_get_status(state->ops);
			if (FLAG(status, CAPT_FL_OFFLINE))
				break;
			usleep(100000);
		}
	}

	capt_capt3_clear_latches(status);
	capt_sendrecv(CAPT_CLEAR_MIS_PRINT, NULL, 0, NULL, 0);
	capt_sendrecv(CAPT_CLEAR_ERROR, NULL, 0, NULL, 0);
	capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);

	/* DoOnline (0x80c0392 / 0x80c0560): wait for !NOTREADY, !CMD_BUSY, !ERROR, !SLEEP */
	for (int i = 0; i < 150; ++i) {
		check_cancel(state);
		status = lbp2900_get_status(state->ops);
		if (status->xstat_eng & (CAPT_ENG_JAM | CAPT_ENG_DOOR_OPEN | CAPT_ENG_NO_CARTRIDGE | CAPT_ENG_SERVICE_CALL))
			return;
		if (!FLAG(status, CAPT_FL_NOTREADY) &&
		    !FLAG(status, CAPT_FL_CMD_BUSY) &&
		    !FLAG(status, CAPT_FL_ERROR) &&
		    !(status->xstat_eng & CAPT_ENG_SLEEP) &&
		    !(status->aux & CAPT_AUX_SAFE_TIMER)) {
			/* Match captmoncnabf GetStatus 500ms (0x1f4) settle timer before GoOnline */
			usleep(500000);
			status = lbp2900_get_status(state->ops);
			if (!FLAG(status, CAPT_FL_NOTREADY) && !FLAG(status, CAPT_FL_CMD_BUSY))
				break;
		}
		usleep(100000);
	}
	log_xstatus_milestone("capt3_before_online", status);

	for (int attempt = 0; attempt < 3; ++attempt) {
		capt_sendrecv(CAPT_GO_ONLINE, magicbuf_2, ARRAY_SIZE(magicbuf_2), NULL, 0);
		for (int i = 0; i < 30; ++i) {
			check_cancel(state);
			usleep(100000);
			status = lbp2900_get_status(state->ops);
			if (!FLAG(status, CAPT_FL_OFFLINE) && !FLAG(status, CAPT_FL_NOTREADY))
				break;
		}
		if (!FLAG(status, CAPT_FL_OFFLINE) && !FLAG(status, CAPT_FL_NOTREADY))
			break;
		fprintf(stderr, "WARNING: CAPT: GoOnline attempt %d still offline (Bas=0x%04x Eng=0x%04x), retrying\n",
			attempt + 1, status->status[0], status->xstat_eng);
		if (status->xstat_eng & CAPT_ENG_SLEEP)
			capt_capt3_leave_sleep(state, "do_online_retry_wake");
	}

	state->capt3_page_num = status->page_decoding;
	log_xstatus_milestone("capt3_after_online", status);
}

static void lbp6000_job_prologue(struct printer_state_s *state)
{
	uint8_t r0 = 0;
	uint16_t assigned_job = 0;
	bool reserved;
	const struct capt_status_s *status;

	job = 0;
	state->sent_job_cont = false;
	state->printer_page_offset = 0;
	state->capt3_page_num = 0;
	state->page_retries = 0;

	capt_get_printer_info(state);
	capt_init_status();
	status = lbp2900_get_status(state->ops);
	log_xstatus_milestone("job_prologue_init", status);

	/* 1. ReservePrinter (0x080a7d24) MUST happen BEFORE LeaveSleep (0x080a805c)!
	 *    Note: 0xA3A2 (AnnounceJob) has zero callers in captmoncnabf. */
	reserved = capt3_reserve_unit_raw(0, &r0, &assigned_job);
	fprintf(stderr, "WARNING: CAPT: ReserveUnit reply[0]=0x%02x job=%u (DevID=0x%04x)\n",
		r0, assigned_job, state->printer_devid);

	if (!reserved) {
		/* Match captmoncnabf stale-job reaper (0x080bff50): if the unit is free
		 * and xstat[28..29] still holds an unclosed CAPTJob#, re-reserve it,
		 * close with SetJobInfo2(flag=5, page=0, zero_time), and release it. */
		uint16_t prev_stale = 0;
		for (int reap = 0; !reserved && reap < 8; ++reap) {
			check_cancel(state);
			status = lbp2900_get_status(state->ops);
			if (!(status->status[0] & CAPT_FL_PRINTER_FREE_BIT) || status->capt_job == 0)
				break;
			uint16_t stale = status->capt_job;
			if (stale == prev_stale)
				break;
			prev_stale = stale;
			uint8_t sr0 = 0;
			uint16_t sjid = 0;
			fprintf(stderr, "WARNING: CAPT: attempting stale job cleanup for CAPTJob#=%u (after ReserveUnit=0x%02x)\n",
				stale, r0);
			if (!capt3_reserve_unit_raw(stale, &sr0, &sjid)) {
				fprintf(stderr, "WARNING: CAPT: ReserveUnit(stale=%u) failed reply[0]=0x%02x\n",
					stale, sr0);
				break;
			}
			job = sjid ? sjid : stale;
			capt3_wait_reserved(state);
			send_job_start_capt3_for_job(job, CAPT_JOBFLAG_CLEANUP, 0, true);
			capt_wait_capt3_ready_ex(state, true, 50);
			capt3_release_unit(state, job, true);
			job = 0;
			reserved = capt3_reserve_unit_raw(0, &r0, &assigned_job);
			fprintf(stderr, "WARNING: CAPT: ReserveUnit retry reply[0]=0x%02x job=%u (after reap %u)\n",
				r0, assigned_job, stale);
		}

		for (int retry = 0; !reserved && (r0 == 0x8d || r0 == 0xcd) && retry < 3; ++retry) {
			check_cancel(state);
			fprintf(stderr, "WARNING: CAPT: ReserveUnit transient busy 0x%02x, retry %d/3\n",
				r0, retry + 1);
			sleep(1);
			reserved = capt3_reserve_unit_raw(0, &r0, &assigned_job);
			fprintf(stderr, "WARNING: CAPT: ReserveUnit retry reply[0]=0x%02x job=%u\n",
				r0, assigned_job);
		}

		if (!reserved) {
			status = lbp2900_get_status(state->ops);
			fprintf(stderr, "ERROR: CAPT: ReserveUnit failed (reply[0]=0x%02x Bas=0x%04x Job=%u Pages=%u/%u/%u/%u) — aborting without sending page data\n",
				r0, status->status[0], status->capt_job,
				status->page_decoding, status->page_printing, status->page_out, status->page_completed);
			exit(1);
		}
	}

	job = assigned_job;
	capt3_wait_reserved(state);

	/* 2. LeaveSleep (0x080a805c): wake from Eng & 0x8000 now that unit is reserved */
	capt_capt3_leave_sleep(state, "job_prologue_wake");
	status = lbp2900_get_status(state->ops);
	capt_capt3_clear_latches(status);

	/* 3. StartJob / PrintContinuous online check (test OFFLINE | NOTREADY | ERROR, NOT UNINIT1!) */
	if (FLAG(status, CAPT_FL_OFFLINE) ||
	    FLAG(status, CAPT_FL_NOTREADY) ||
	    FLAG(status, CAPT_FL_ERROR) ||
	    status->page_decoding != status->page_completed) {
		capt_capt3_do_online(state, "job_prologue_purge_stale");
	} else {
		/* Already online and idle (Bas=0xbc20, StartedPage == PrintedPage):
		 * continue numbering from current hardware counter (PrintContinuous). */
		state->capt3_page_num = status->page_decoding;
	}

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp3010_gpio_init, ARRAY_SIZE(lbp3010_gpio_init), NULL, 0);
	capt_wait_capt3_ready(state);

	send_job_start_capt3(CAPT_JOBFLAG_START, 0);
	capt_wait_capt3_ready(state);
	log_xstatus_milestone("job_prologue_done", lbp2900_get_status(state->ops));
}

static bool lbp2900_page_prologue(struct printer_state_s *state, const struct page_dims_s *dims)
{
	const struct capt_status_s *status;
	size_t s;
	uint8_t buf[16];

	uint8_t sz = 0x00; /* paper size byte from tPaperSizeTbl */
	uint8_t save = dims->toner_save; /* TonerSave */
	uint8_t fm = 0x00; /* MediaType (fuser/media mode) */

	uint8_t td = (dims->ink_k > 0) ? (uint8_t)(dims->ink_k << 2) : 0x1C;
	uint8_t bpp = (dims->bits_per_pixel == 2) ? 0x02 : 0x01;
	uint8_t ss = (capt_job_opts.super_smooth >= 0)
		? (uint8_t)capt_job_opts.super_smooth : state->ops->super_smooth;
	uint16_t model_const = state->ops->is_capt3
		? (state->printer_devid ? state->printer_devid : state->ops->default_devid)
		: 0x2A30;

	uint8_t paper_type = 0x00;

	switch (dims->media_type) {
		case 0x80:
		case 0x00:
			/* Plain Paper (SetPageInfo sets paper_type=0x00, fm=0x01) */
			fm = 0x01;
			paper_type = 0x00;
			break;
		case 0x02:
			/* Plain Paper L */
			fm = 0x02;
			paper_type = 0x04;
			break;
		case 0x01:
			/* Thick Paper */
			fm = 0x01;
			paper_type = 0x03;
			break;
		case 0x03:
			/* Thick Paper H */
			fm = 0x03;
			paper_type = 0x05;
			break;
		case 0x04:
			/* Transparency */
			fm = 0x13;
			paper_type = 0x24;
			break;
		case 0x05:
			/* Envelope */
			fm = 0x05;
			paper_type = 0x07;
			break;
		default:
			fm = 0x01;
			paper_type = 0x00;
	}
	fprintf(stderr, "DEBUG: CAPT: media_type=%u, fm=%u, paper_type=0x%02x, bpp=%u, ss=%u, model=0x%04x\n",
		dims->media_type, fm, paper_type, bpp, ss, model_const);

	if ( strncmp(dims->media_size, "A4", 2) == 0 ) sz = 0x02;
	else if ( strncmp(dims->media_size, "A5", 2) == 0 ) sz = 0x03;
	else if ( strncmp(dims->media_size, "B5", 2) == 0 ) sz = 0x07;
	else if ( strncmp(dims->media_size, "Executive", 9) == 0 ) sz = 0x0A;
	else if ( strncmp(dims->media_size, "Legal", 5) == 0 ) sz = 0x0C;
	else if ( strncmp(dims->media_size, "Letter", 6) ==0 ) sz = 0x0D;
	else if ( strncmp(dims->media_size, "EnvC5", 5) ==0 ) sz = 0x15;
	else if ( strncmp(dims->media_size, "Env10", 5) == 0 ) sz = 0x16;
	else if ( strncmp(dims->media_size, "EnvMonarch", 10) == 0 ) sz = 0x17;
	else if ( strncmp(dims->media_size, "EnvDL", 5) == 0 ) sz = 0x18;
	else if ( strncmp(dims->media_size, "3x5", 3) ==0 ) sz = 0x40;
	else if ( strncmp(dims->media_size, "PRC16K", 6) ==0 ) sz = 0xD4;
	else sz = 0x02;
	fprintf(stderr, "DEBUG: CAPT: media_size=%s, sz=0x%02x\n", dims->media_size, sz);

	/* Save paper size byte for use in out-of-paper SetLEDStatus payload. */
	state->paper_sz = sz;

	/* Reset streaming-mode and abort flags for each new page. */
	state->startprint_sent = false;
	state->page_aborted = false;

	/* IC_BEGIN_PAGE (D0A0) 40-byte payload per protocol §2.14:
	 * idx  0- 1: PageSeq (set to 0x0000 here; sequence filled per page)
	 * idx  2- 3: ModelConst = 0x2a30 for LBP3000 (LE: 0x30, 0x2a)
	 * idx  4   : PaperSzByte
	 * idx  5   : Unk6 = 0x00 (Windows value)
	 * idx  6   : PaperSrc = 0x00 (auto-feed)
	 * idx  7   : 0x00
	 * idx  8-11: TonerDensity — all 4 bytes equal (default 0x1f)
	 * idx 12   : PaperType (special_mode_for_papertype: 0x00=Plain, 0x20=Env, 0x24=Trans)
	 * idx 13   : ResFlag = 0x11 (600 dpi constant for LBP3000, NOT media_adapt)
	 * idx 14   : Fixed_04 = 0x04 (CNTblModel=1)
	 * idx 15   : Fixed_00 = 0x00
	 * idx 16   : Fixed_01 = 0x01
	 * idx 17   : Fixed_01b = 0x01
	 * idx 18   : SuperSmooth = 0x02 (CNSuperSmooth for LBP3000)
	 * idx 19   : TonerSave = 0x00 off by default
	 * idx 20   : Unk21 = 0x00 (Windows value)
	 * idx 21   : 0x00 for LBP3000
	 * idx 22-23: MarginW uint16 LE
	 * idx 24-25: MarginH uint16 LE
	 * idx 26-27: LineSize uint16 LE
	 * idx 28-29: ImgHeight uint16 LE
	 * idx 30-31: PaperW uint16 LE
	 * idx 32-33: PaperH uint16 LE
	 * idx 34-35: FixFlags uint16 LE = 0x0000 for plain paper, no duplex
	 * idx 36   : MediaType = 0x01 for Plain/Plain L
	 * idx 37-39: 0x00 padding
	 * Total: 40 bytes for LBP3000 (CNTblModel=1)
	 */
	/* IC_BEGIN_PAGE (D0A0):
	 * Canon libcaptfilter Cmd_ICBeginPage (40-byte payload for CNTblModel <= 10)
	 * and Cmd_ICBeginPage_30 (68-byte payload = 40 bytes + 28 zero bytes for CAPT 3.0).
	 * NOTE: SetPageInfo places MarginH (top margin) at idx 22..23 (+0x1a)
	 * and MarginW (left margin) at idx 24..25 (+0x1c)! */
	uint8_t pageparms[68] = {
		/* idx  0- 7 */
		0x00, 0x00, LO(model_const), HI(model_const), sz, 0x00, 0x00, 0x00,
		/* idx  8-15: TonerDensity (4 uniform bytes), PaperType, ResFlag, Fixed_04, Fixed_00 */
		td, td, td, td, paper_type, dims->media_adapt, 0x04, 0x00,
		/* idx 16-21: BitsPerPixel, Fixed_01b, SuperSmooth, TonerSave, 0x00, 0x00 */
		bpp, 0x01, ss, save, 0x00, 0x00,
		/* idx 22-25: MarginH LE (top margin px), MarginW LE (left margin px) */
		LO(dims->margin_height), HI(dims->margin_height),
		LO(dims->margin_width), HI(dims->margin_width),
		/* idx 26-29: LineSize LE (bytes, mod 4 == 0), ImgHeight LE (even lines) */
		LO(dims->line_size), HI(dims->line_size),
		LO(dims->num_lines), HI(dims->num_lines),
		/* idx 30-33: PaperW LE, PaperH LE */
		LO(dims->paper_width), HI(dims->paper_width),
		LO(dims->paper_height), HI(dims->paper_height),
		/* idx 34-39: FixFlags=0x0000, MediaType (fm), padding */
		0x00, 0x00, fm, 0x00, 0x00, 0x00,
		/* idx 40-67: zero-initialized extended CAPT 3.0 fields */
	};
	if (model_const == 0x09BC || model_const == 0x09BD) {
		/* Canon SetStAndrInfo / SetLenhamInfo default CNSpecialPrintAdjustmentA=Mode1 */
		pageparms[54] = 0x40;
	}
	size_t pageparms_len = (capt_job_opts.d0a0_len == 40 || capt_job_opts.d0a0_len == 68)
		? (size_t)capt_job_opts.d0a0_len
		: (state->ops->is_capt3 ? 68 : 40);

	fprintf(stderr, "WARNING: CAPT: page %u D0A0 Model=0x%04x MarginH=%u MarginW=%u LineSize=%u ImgHeight=%u Paper=%ux%u Res=0x%02x BPP=%u SS=%u len=%u\n",
		state->ipage, model_const, dims->margin_height, dims->margin_width, dims->line_size,
		dims->num_lines, dims->paper_width, dims->paper_height, dims->media_adapt, bpp, ss, (unsigned)pageparms_len);

	status = lbp2900_get_status(state->ops);
	if (state->ops->is_capt3) {
		if (FLAG(status, CAPT_FL_OFFLINE) ||
		    FLAG(status, CAPT_FL_NOTREADY) ||
		    (status->xstat_eng & CAPT_ENG_SLEEP)) {
			capt_capt3_do_online(state, "page_prologue_do_online");
			status = lbp2900_get_status(state->ops);
		}
		if (FLAG(status, CAPT_FL_OFFLINE) || FLAG(status, CAPT_FL_NOTREADY)) {
			const char *reason =
				(status->xstat_eng & CAPT_ENG_SLEEP)        ? "SLEEP" :
				(status->xstat_eng & CAPT_ENG_DOOR_OPEN)    ? "DOOR_OPEN" :
				(status->xstat_eng & CAPT_ENG_NO_CARTRIDGE) ? "NO_CARTRIDGE" :
				(status->xstat_eng & CAPT_ENG_JAM)          ? "PAPER_JAM" :
				(status->xstat_eng & CAPT_ENG_CLEANING)     ? "CLEANING" :
				(status->xstat_pap == 0x00)                 ? "NO_PAPER" : "NOT_READY";
			fprintf(stderr, "ERROR: CAPT: printer refused GoOnline [%s] (Bas=0x%04x Aux=0x%02x Cnt=0x%02x Pap=0x%02x Eng=0x%04x) — releasing unit without sending video\n",
				reason, status->status[0], status->aux, status->xstat_cnt, status->xstat_pap, status->xstat_eng);
			capt3_close_and_release(state, CAPT_JOBFLAG_ABORT,
				(uint16_t)(state->ipage > 0 ? state->ipage - 1 : 0), false);
			exit(1);
		}
	} else if (FLAG(status, CAPT_FL_UNINIT1) || FLAG(status, CAPT_FL_OFFLINE)) {
		log_xstatus_milestone("page_prologue_clear_before_online", status);
		capt_sendrecv(CAPT_CLEAR_MIS_PRINT, NULL, 0, NULL, 0);
		capt_sendrecv(CAPT_CLEAR_ERROR, NULL, 0, NULL, 0);
		capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);
		lbp2900_wait_ready(state->ops);
		capt_sendrecv(CAPT_GO_ONLINE, magicbuf_2, ARRAY_SIZE(magicbuf_2), NULL, 0);
		lbp2900_wait_ready(state->ops);
		log_xstatus_milestone("page_prologue_after_online", lbp2900_get_status(state->ops));
	}

	while (1) {
		check_cancel(state);
		if (! FLAG(lbp2900_get_status(state->ops), CAPT_FL_CMD_BUSY))
			break;
		usleep(100000);
	}

	if (state->ops->is_capt3)
		state->capt3_page_num += 1;

	capt_multi_begin(CAPT_MULTI_COMMAND);
	capt_multi_add(CAPT_IC_BEGIN_PAGE, pageparms, pageparms_len);
	s = hiscoa_format_params(buf, sizeof(buf), &hiscoa_default_params);
	capt_multi_add(CAPT_IC_BLACK_PLANE, buf, s);
	capt_multi_add(CAPT_IC_BEGIN_DATA, NULL, 0);
	capt_multi_add(CAPT_IC_END_PAGE, NULL, 0);
	capt_multi_send();

	return true;
}

/*
 * Out-of-paper recovery sequence (protocol §3.2, §9 notes 11-12).
 *
 * Called when GetBasicStatus shows NOTREADY|OFFLINE and GetExtendedStatus
 * confirms PRINT_REJECTED + Pap==0x00.
 *
 * Returns after the printer is back online and ready to reprint.
 * Callers should track pages_printed_before_error for reprint logic.
 */
static void lbp3000_oop_recovery(struct printer_state_s *state)
{
	const struct capt_status_s *status;

	fprintf(stderr, "DEBUG: CAPT: out-of-paper recovery starting\n");

	/* 1. GetInputStatus — triggered by Bas1 & NEED_INPUT_STATUS; byte3=0x80 confirms paper-out */
	capt_sendrecv(CAPT_GET_INPUT_STATUS, NULL, 0, NULL, 0);
	/* 2. GetBasicStatus */
	lbp2900_get_status(state->ops);
	/* 3. GetExtendedStatus — Cnt=0x40 (PRINT_REJECTED), Pap=0x00 */
	capt_get_xstatus_only();

	/* 4. ClearMisPrint */
	capt_sendrecv(CAPT_CLEAR_MIS_PRINT, NULL, 0, NULL, 0);
	/* 5. ClearError */
	capt_sendrecv(CAPT_CLEAR_ERROR, NULL, 0, NULL, 0);
	/* 6. DiscardData */
	capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);

	/* 7. GetBasicStatus */
	lbp2900_get_status(state->ops);
	/* 8. GetExtendedStatus — Bas=0x10 (offline), Cnt=0x00 (cleared) */
	capt_get_xstatus_only();

	/* 9. GoOnline — pulse online to RESET page counters to 0 */
	if (state->ops->is_capt3)
		capt_sendrecv(CAPT_GO_ONLINE, magicbuf_2, ARRAY_SIZE(magicbuf_2), NULL, 0);
	else
		capt_sendrecv(CAPT_GO_ONLINE, magicbuf_linux_online, ARRAY_SIZE(magicbuf_linux_online), NULL, 0);
	/* 10. GetBasicStatus — byte1 → 0x00 */
	lbp2900_get_status(state->ops);
	/* 11. GetExtendedStatus — Start=0, Printing=0, Shipped=0, Printed=0 (ALL RESET) */
	capt_get_xstatus_only();

	/* 12. GetBasicStatus */
	lbp2900_get_status(state->ops);

	/* 13. SetLEDStatus(NoPaper):
	 *   byte1 = CAPT_INTSTAT_NO_PAPER (9)
	 *   byte2 = 0x00
	 *   byte3 = CAPT_HSCODE_NO_PAPER (1)
	 *   byte4 = paper_size_id
	 *   byte5 = 0x01
	 *   bytes 6-8 = 0x00
	 *   bytes 9-12 = CAPT_HOSTERR_NO_PAPER (0x00010000 LE)
	 *
	 * Using 12-byte payload matching lbp2900_gpio_init format. */
	capt_sendrecv(CAPT_SET_LED_STATUS, state->ops->gpio_blink, state->ops->gpio_blink_size, NULL, 0);

	/* 14. GetBasicStatus */
	lbp2900_get_status(state->ops);
	/* 15. GetExtendedStatus */
	capt_get_xstatus_only();

	/* 16. GoOffline — go offline to wait */
	capt_sendrecv(CAPT_GO_OFFLINE, lbp3000_job_init, ARRAY_SIZE(lbp3000_job_init), NULL, 0);
	/* 17. GetBasicStatus — byte1 = 0x10 (offline) */
	lbp2900_get_status(state->ops);

	fprintf(stderr, "DEBUG: CAPT: out-of-paper: waiting for user to insert paper\n");

	/* [Wait for user — poll loop:]
	 * 18. Poll GetBasicStatus repeatedly until NEED_INPUT_STATUS bit set
	 *     (user inserts paper and presses physical go button). */
	while (1) {
		status = lbp2900_get_status(state->ops);
		/* CAPT_FL2_NEED_INPUT_STATUS (byte 2 bit 0x02) signals button press */
		if (FLAG(status, CAPT_FL_NEED_INPUT_STATUS))
			break;
		usleep(100000);
	}

	/* 19. NEED_INPUT_STATUS is set: paper inserted and button pressed. */
	/* GetInputStatus — byte3 changes from 0x80 → 0xc0 (engine ready) */
	capt_sendrecv(CAPT_GET_INPUT_STATUS, NULL, 0, NULL, 0);

	/* SetLEDStatus(0) — clear NoPaper LED (all 12 payload bytes = 0x00) */
	capt_sendrecv(CAPT_SET_LED_STATUS, state->ops->gpio_init, state->ops->gpio_init_size, NULL, 0);

	/* ClearMisPrint */
	capt_sendrecv(CAPT_CLEAR_MIS_PRINT, NULL, 0, NULL, 0);
	/* ClearError */
	capt_sendrecv(CAPT_CLEAR_ERROR, NULL, 0, NULL, 0);
	/* DiscardData */
	capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);

	/* GetBasicStatus */
	lbp2900_get_status(state->ops);
	/* GetExtendedStatus */
	capt_get_xstatus_only();

	/* GoOnline — bring back online, resets counters again */
	if (state->ops->is_capt3)
		capt_sendrecv(CAPT_GO_ONLINE, magicbuf_2, ARRAY_SIZE(magicbuf_2), NULL, 0);
	else
		capt_sendrecv(CAPT_GO_ONLINE, magicbuf_linux_online, ARRAY_SIZE(magicbuf_linux_online), NULL, 0);
	/* GetBasicStatus — byte1 → 0x00 */
	lbp2900_get_status(state->ops);
	/* GetExtendedStatus — all counters 0 again */
	capt_get_xstatus_only();

	fprintf(stderr, "DEBUG: CAPT: out-of-paper recovery complete, counters reset to 0\n");
	/* After recovery, page counters are reset to 0.
	 * Caller must track pages_printed_before_error to know where to resume. */
}

static bool lbp6000_page_epilogue(struct printer_state_s *state, const struct page_dims_s *dims)
{
	(void) dims;
	const struct capt_status_s *status;
	uint16_t target_page = state->capt3_page_num ? state->capt3_page_num : (uint16_t)state->ipage;

	if (!state->page_aborted) {
		capt_send(CAPT_IC_BLACK_END, NULL, 0);

		if (!state->startprint_sent) {
			/* Match captmoncnabf C_Send::SendImageQueue (0x80a0b44 / 0x80a1630):
			 * Wait until StartedPage (s[14..15] == page_decoding) >= target_page,
			 * NOT s[34..35] (StartPrintCount, which only increments AFTER StartPrint). */
			for (int i = 0; i < 150; ++i) {
				check_cancel(state);
				status = lbp2900_get_status(state->ops);
				if (status->page_decoding >= target_page && !FLAG(status, CAPT_FL_CMD_BUSY))
					break;
				usleep(100000);
			}
			if (status->page_decoding > target_page)
				target_page = status->page_decoding;
			log_xstatus_milestone("capt3_before_fire", status);

			send_job_start_capt3(CAPT_JOBFLAG_CONT, (uint16_t)state->ipage);
			state->sent_job_cont = true;
			capt_wait_capt3_ready(state);

			uint8_t fbuf[2] = { LO(target_page), HI(target_page) };
			capt_sendrecv(CAPT_START_PRINT, fbuf, 2, NULL, 0);
			state->startprint_sent = true;
			capt_wait_capt3_ready(state);
		} else {
			status = lbp2900_get_status(state->ops);
			log_xstatus_milestone("capt3_streamed_fire", status);
			if (!state->sent_job_cont) {
				send_job_start_capt3(CAPT_JOBFLAG_CONT, (uint16_t)state->ipage);
				state->sent_job_cont = true;
				capt_wait_capt3_ready(state);
			}
		}
	}

	uint16_t prev_bas = 0xFFFF;
	uint8_t prev_cnt = 0xFF;
	uint16_t prev_prt = 0xFFFF;
	uint16_t prev_out = 0xFFFF;

	for (int poll = 0; poll < 360; ++poll) {
		check_cancel(state);
		status = lbp2900_get_status(state->ops);
		if (status->status[0] != prev_bas || status->xstat_cnt != prev_cnt ||
		    status->page_printing != prev_prt || status->page_out != prev_out) {
			log_xstatus_milestone("capt3_printing_poll", status);
			prev_bas = status->status[0];
			prev_cnt = status->xstat_cnt;
			prev_prt = status->page_printing;
			prev_out = status->page_out;
		}

		if (status->page_out >= target_page || status->page_completed >= target_page) {
			state->page_retries = 0;
			return true;
		}

		if (status->xstat_eng & (CAPT_ENG_JAM | CAPT_ENG_DOOR_OPEN | CAPT_ENG_NO_CARTRIDGE)) {
			fprintf(stderr, "ERROR: CAPT: hardware engine error Eng=0x%04x — aborting\n",
				status->xstat_eng);
			capt3_close_and_release(state, CAPT_JOBFLAG_ABORT, (uint16_t)state->ipage, false);
			exit(1);
		}

		if (status->xstat_pap == 0x00 && (status->xstat_cnt & CAPT_CNT_PRINT_REJECTED)) {
			fprintf(stderr, "WARNING: CAPT: out-of-paper detected (Cnt=0x%02x, Pap=0x%02x)\n",
				status->xstat_cnt, status->xstat_pap);
			return false;
		}

		if (FLAG(status, CAPT_FL_OFFLINE)) {
			if (++state->page_retries > 3) {
				fprintf(stderr, "ERROR: CAPT: printer went offline repeatedly on page %u (Bas=0x%04x Cnt=0x%02x Eng=0x%04x) — aborting\n",
					state->ipage, status->status[0], status->xstat_cnt, status->xstat_eng);
				capt3_close_and_release(state, CAPT_JOBFLAG_ABORT, (uint16_t)state->ipage, false);
				exit(1);
			}
			fprintf(stderr, "WARNING: CAPT: controller offline during print (Bas=0x%04x Cnt=0x%02x), retry %u/3\n",
				status->status[0], status->xstat_cnt, state->page_retries);
			return false;
		}
		usleep(250000);
	}

	fprintf(stderr, "ERROR: CAPT: timed out waiting for page %u to ship (Bas=0x%04x)\n",
		target_page, status->status[0]);
	capt3_close_and_release(state, CAPT_JOBFLAG_ABORT, (uint16_t)state->ipage, false);
	exit(1);
}

static void lbp6000_job_epilogue(struct printer_state_s *state)
{
	const struct capt_status_s *status;
	uint16_t target_page = state->capt3_page_num ? state->capt3_page_num : (uint16_t)state->ipage;
	bool completed = false;

	if (job == 0)
		return;

	for (int i = 0; i < 300; ++i) {
		check_cancel(state);
		status = lbp2900_get_status(state->ops);
		if (status->page_completed >= target_page &&
		    !(status->aux & CAPT_AUX_PAPER_DELIVERY)) {
			log_xstatus_milestone("capt3_job_complete", status);
			completed = true;
			break;
		}
		usleep(200000);
	}

	if (!completed) {
		fprintf(stderr, "WARNING: CAPT: job %u timed out waiting for page_completed >= %u — closing with ABORT\n",
			job, target_page);
	}

	capt3_close_and_release(state,
		completed ? CAPT_JOBFLAG_COMPLETE : CAPT_JOBFLAG_ABORT,
		(uint16_t)state->ipage, true);
}

static bool lbp2900_page_epilogue(struct printer_state_s *state, const struct page_dims_s *dims)
{
	(void) dims;
	const struct capt_status_s *status;

	/*
	 * Printer-relative page number: after an OOP recovery the printer's
	 * internal counters (Start / Printing / Printed) are reset to 0 by
	 * GoOnline.  printer_page_offset records how many host pages were
	 * already processed before the reset, so pipage is always the value
	 * the printer itself will report for the current page.
	 */
	unsigned pipage = state->ipage - state->printer_page_offset;

	/*
	 * IC_BLACK_END / StartPrint sequencing (protocol §2.18a):
	 *
	 * Normal mode (startprint_sent == false):
	 *   all chunks fit in buffer → send IC_BLACK_END → StartPrint(N)
	 *
	 * Streaming mode (startprint_sent == true):
	 *   StartPrint(N) was already sent mid-stream → send IC_BLACK_END only
	 *   (ops_send_band_hiscoa already drained BufLevel to >= 1 before returning)
	 */
	capt_send(CAPT_IC_BLACK_END, NULL, 0);

	if (!state->startprint_sent) {
		/* Normal mode: poll until the printer's decoder has accepted this page's
		 * descriptor (Start == pipage), then send StartPrint immediately.
		 * Do NOT call lbp2900_wait_ready() here — CMD_BUSY (0x04) is set
		 * throughout physical printing of the previous page and will not clear
		 * until it finishes, which defeats pipeline parallelism.
		 *
		 * Fast-path: if Start==pipage was already confirmed during IC_VIDEO_DATA
		 * upload, skip the poll loop entirely (spec §3.3, §14 Rule 10). */
		status = lbp2900_get_status(state->ops);
		if (status->page_decoding != pipage) {
			/* Start not yet confirmed — poll until Start==pipage exact match (spec §3.3) */
			do {
				usleep(100000);
				status = lbp2900_get_status(state->ops);
			} while (status->page_decoding != pipage);
		}

		/* Send StartPrint immediately — no CMD_BUSY wait needed. */
		uint8_t buf[2] = { LO(pipage), HI(pipage) };
		capt_sendrecv(CAPT_START_PRINT, buf, 2, NULL, 0);
	}

	/* SetJobInfo2(flag=6) at job end is now sent once in lbp2900_job_epilogue,
	 * not per-page here, per protocol §2.7 §3.1.1. */

	while (1) {
		status = lbp2900_get_status(state->ops);

		/* SetJobInfo2(flag=2): send ONCE at first inter-page idle when Printed >= 1.
		 * Spec §5, §11, §14 Rule 13: fire after StartPrint, during between-pages wait. */
		if (!state->sent_job_cont && status->page_completed >= 1) {
			send_job_start(CAPT_JOBFLAG_CONT);
			state->sent_job_cont = true;
		}

		/* On CAPT 3.0 (LBP6000/LBP6020), sending the next page's D0A9 while the
		 * current page is only in page_printing (before page_out reaches pipage)
		 * overwrites active video parameters and shifts subsequent pages. */
		if (state->ops->is_capt3) {
			if (status->page_out >= pipage || status->page_completed >= pipage)
				return true;
		} else {
			if (status->page_printing >= pipage)
				return true;
		}

		/*
		 * Out-of-paper detection (protocol §3.2, §9 notes 11-12):
		 * Byte 1: NOTREADY (0x02) | OFFLINE (0x10) set during printing.
		 * Confirm via GetExtendedStatus: PRINT_REJECTED (Cnt & 0x40) AND Pap == 0x00.
		 */
		if ((FLAG(status, CAPT_FL_NOTREADY) || FLAG(status, CAPT_FL_OFFLINE))
		    && !FLAG(status, CAPT_FL_PRINTING)
		    && !FLAG(status, CAPT_FL_PROCESSING1)) {
			/* Confirm with GetExtendedStatus — this populates xstat_cnt and xstat_pap */
			status = capt_get_xstatus_only();
			/* Do NOT call lbp2900_get_status() here — it would overwrite xstat fields */
			if ((status->xstat_cnt & CAPT_CNT_PRINT_REJECTED)
			    && status->xstat_pap == 0x00) {
				fprintf(stderr, "DEBUG: CAPT: out-of-paper confirmed (Cnt=0x%02x, Pap=0x%02x)\n",
					status->xstat_cnt, status->xstat_pap);
				/*
				 * Track pages printed before the error for reprint logic.
				 * Page counters will reset to 0 after GoOnline in recovery.
				 */
				state->pages_printed_before_error = (int)status->page_completed;
				lbp3000_oop_recovery(state);
				/*
				 * After recovery the printer's Start/Printing/Printed counters
				 * have been reset to 0 by GoOnline.  Record the offset so that
				 * pipage = ipage - printer_page_offset is correct for the reprint.
				 * The page that triggered OOP was never physically printed, so the
				 * offset is (ipage - 1): the next attempt at ipage maps to pipage=1.
				 */
				state->printer_page_offset = state->ipage - 1;
				fprintf(stderr, "DEBUG: CAPT: printer_page_offset set to %u (ipage=%u)\n",
					state->printer_page_offset, state->ipage);
				/*
				 * Return false so the caller can reprint the affected page.
				 */
				return false;
			}
		}

		/*
		 * Fatal hardware errors: paper jam (Eng bit 0x0100) or door open
		 * (Eng bits 0x4000).  These conditions cannot be recovered by the
		 * driver.  Release the reserved unit so the printer is not left
		 * in a locked state, then abort.
		 */
		if (status->xstat_eng & (CAPT_ENG_JAM | CAPT_ENG_DOOR_OPEN)) {
			const char *reason = (status->xstat_eng & CAPT_ENG_JAM)
				? "paper jam" : "door open";
			fprintf(stderr, "ERROR: CAPT: fatal printer error: %s (Eng=0x%04x) — aborting\n",
				reason, status->xstat_eng);
			uint8_t jbuf[2] = { LO(job), HI(job) };
			capt_sendrecv(CAPT_RELEASE_UNIT, jbuf, 2, NULL, 0);
			exit(1);
		}

		/* Legacy no-paper flags from extended status */
		if (FLAG(status, CAPT_FL_NOPAPER2) || FLAG(status, CAPT_FL_NOTREADY)) {
			fprintf(stderr, "DEBUG: CAPT: no paper\n");
			if (FLAG(status, CAPT_FL_PRINTING) || FLAG(status, CAPT_FL_PROCESSING1))
				continue;
			return false;
		}
		usleep(100000);
	}
}

static void lbp2900_job_epilogue(struct printer_state_s *state)
{
	uint8_t jbuf[2] = { LO(job), HI(job) };
	unsigned pipage = state->ipage > state->printer_page_offset
		? state->ipage - state->printer_page_offset : state->ipage;

	/* Wait for all pages to complete and paper delivery to finish BEFORE
	 * sending JobEnd + ReleaseUnit so the final sheet is never aborted. */
	for (int i = 0; i < 600; ++i) {
		const struct capt_status_s *s = capt_get_xstatus_only();
		if (s->xstat_eng & (CAPT_ENG_JAM | CAPT_ENG_DOOR_OPEN)) {
			fprintf(stderr, "ERROR: CAPT: engine error during delivery (Eng=0x%04x)\n",
				s->xstat_eng);
			break;
		}
		if (s->page_completed >= pipage && !(s->aux & CAPT_AUX_PAPER_DELIVERY))
			break;
		usleep(100000);
	}

	send_job_start(CAPT_JOBFLAG_END);
	capt_sendrecv(CAPT_RELEASE_UNIT, jbuf, 2, NULL, 0);
}

static void lbp2900_page_setup(struct printer_state_s *state,
		struct page_dims_s *dims,
		unsigned width, unsigned height)
{
	/* FIXME: Do we still need this function? */
	(void) state;
	(void) width;
	(void) height;
	(void) dims;
	/* Get raster dimensions straight from CUPS in paper.c */
	//dims->num_lines = dims->paper_height;
	//dims->line_size = dims->paper_width / 8;
	//dims->band_size = 70;
}

static void lbp2900_cancel_cleanup(struct printer_state_s *state)
{
	(void) state;
	uint8_t jbuf[2] = { LO(job), HI(job) };

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp2900_gpio_init, ARRAY_SIZE(lbp2900_gpio_init), NULL, 0);
	send_job_start(CAPT_JOBFLAG_ABORT);
	capt_sendrecv(CAPT_RELEASE_UNIT, jbuf, 2, NULL, 0);
}

static void lbp3010_cancel_cleanup(struct printer_state_s *state)
{
	if (job == 0)
		return;

	const struct capt_status_s *status = lbp2900_get_status(state->ops);

	if (!FLAG(status, CAPT_FL_OFFLINE))
		capt_sendrecv(CAPT_GO_OFFLINE, lbp3000_job_init, ARRAY_SIZE(lbp3000_job_init), NULL, 0);
	capt_sendrecv(CAPT_DISCARD_DATA, NULL, 0, NULL, 0);
	capt_sendrecv(CAPT_SET_LED_STATUS, lbp3010_gpio_init, ARRAY_SIZE(lbp3010_gpio_init), NULL, 0);
	capt3_close_and_release(state, CAPT_JOBFLAG_ABORT, (uint16_t)state->ipage, false);
}

static void lbp2900_wait_user(struct printer_state_s *state)
{
	(void) state;

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp2900_gpio_blink, ARRAY_SIZE(lbp2900_gpio_blink), NULL, 0);
	lbp2900_wait_ready(state->ops);

	while (1) {
		const struct capt_status_s *status = lbp2900_get_status(state->ops);
		if (FLAG(status, CAPT_FL_BUTTON_ON)) {
			fprintf(stderr, "DEBUG: CAPT: button activated\n");
		}
		if (FLAG(status, CAPT_FL_BUTTON)) {
			fprintf(stderr, "DEBUG: CAPT: button pressed\n");
			break;
		}
		usleep(100000);
	}

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp2900_gpio_init, ARRAY_SIZE(lbp2900_gpio_init), NULL, 0);
	lbp2900_wait_ready(state->ops);
}

static void lbp3010_wait_user(struct printer_state_s *state)
{
	capt_sendrecv(CAPT_SET_LED_STATUS, lbp3010_gpio_blink, ARRAY_SIZE(lbp3010_gpio_blink), NULL, 0);
	capt_wait_capt3_ready(state);

	for (int i = 0; i < 120; ++i) {
		check_cancel(state);
		const struct capt_status_s *status = lbp2900_get_status(state->ops);
		if (status->xstat_pap != 0x00 && !(status->xstat_cnt & CAPT_CNT_PRINT_REJECTED))
			break;
		sleep(1);
	}

	capt_sendrecv(CAPT_SET_LED_STATUS, lbp3010_gpio_init, ARRAY_SIZE(lbp3010_gpio_init), NULL, 0);
	capt_wait_capt3_ready(state);
}

static struct lbp2900_ops_s lbp2900_ops = {
	.ops = {
		.job_prologue = lbp3000_job_prologue,
		.job_epilogue = lbp2900_job_epilogue,
		.page_setup = lbp2900_page_setup,
		.page_prologue = lbp2900_page_prologue,
		.page_epilogue = lbp2900_page_epilogue,
		.compress_band = ops_compress_band_hiscoa,
		.send_band = ops_send_band_hiscoa,
		.cancel_cleanup = lbp2900_cancel_cleanup,
		.wait_user = lbp2900_wait_user,
		.get_status = capt_get_xstatus,
		.is_capt3 = false,
		.super_smooth = 0x02,
		.gpio_init = lbp2900_gpio_init,
		.gpio_init_size = ARRAY_SIZE(lbp2900_gpio_init),
		.gpio_blink = lbp2900_gpio_blink,
		.gpio_blink_size = ARRAY_SIZE(lbp2900_gpio_blink)
	},
	.get_status = capt_get_xstatus,
	.wait_ready = capt_wait_ready,
};
register_printer("LBP2900", lbp2900_ops.ops, WORKS);

static struct lbp2900_ops_s lbp3000_ops = {
	.ops = {
		.job_prologue = lbp3000_job_prologue,	/* different job prologue */
		.job_epilogue = lbp2900_job_epilogue,
		.page_setup = lbp2900_page_setup,
		.page_prologue = lbp2900_page_prologue,
		.page_epilogue = lbp2900_page_epilogue,
		.compress_band = ops_compress_band_hiscoa,
		.send_band = ops_send_band_hiscoa,
		.cancel_cleanup = lbp2900_cancel_cleanup,
		.wait_user = lbp2900_wait_user,
		.get_status = capt_get_xstatus,
		.is_capt3 = false,
		.super_smooth = 0x02,
		.gpio_init = lbp2900_gpio_init,
		.gpio_init_size = ARRAY_SIZE(lbp2900_gpio_init),
		.gpio_blink = lbp2900_gpio_blink,
		.gpio_blink_size = ARRAY_SIZE(lbp2900_gpio_blink)
	},
	.get_status = capt_get_xstatus,
	.wait_ready = capt_wait_ready,
};
register_printer("LBP3000", lbp3000_ops.ops, EXPERIMENTAL);

static struct lbp2900_ops_s lbp3010_ops = {
	.ops = {
		.job_prologue = lbp3010_job_prologue,
		.job_epilogue = lbp2900_job_epilogue,
		.page_setup = lbp2900_page_setup,
		.page_prologue = lbp2900_page_prologue,
		.page_epilogue = lbp2900_page_epilogue,
		.compress_band = ops_compress_band_hiscoa,
		.send_band = ops_send_band_hiscoa,
		.cancel_cleanup = lbp3010_cancel_cleanup,
		.wait_user = lbp3010_wait_user,
		.get_status = capt_get_xstatus_only,
		.is_capt3 = true,
		.capt3_2bpp_at_600 = false,
		.default_devid = 0x09BA,
		.super_smooth = 0x02,
		.gpio_init = lbp3010_gpio_init,
		.gpio_init_size = ARRAY_SIZE(lbp3010_gpio_init),
		.gpio_blink = lbp3010_gpio_blink,
		.gpio_blink_size = ARRAY_SIZE(lbp3010_gpio_blink)
	},
	.get_status = capt_get_xstatus_only,
	.wait_ready = capt_wait_xready_only,
};

static struct lbp2900_ops_s lbp6000_ops = {
	.ops = {
		.job_prologue = lbp6000_job_prologue,
		.job_epilogue = lbp6000_job_epilogue,
		.page_setup = lbp2900_page_setup,
		.page_prologue = lbp2900_page_prologue,
		.page_epilogue = lbp6000_page_epilogue,
		.compress_band = ops_compress_band_hiscoa,
		.send_band = ops_send_band_hiscoa,
		.cancel_cleanup = lbp3010_cancel_cleanup,
		.wait_user = lbp3010_wait_user,
		.get_status = capt_get_xstatus_only,
		.is_capt3 = true,
		.capt3_2bpp_at_600 = false,
		.default_devid = 0x09BC,
		.super_smooth = 0x00,
		.gpio_init = lbp3010_gpio_init,
		.gpio_init_size = ARRAY_SIZE(lbp3010_gpio_init),
		.gpio_blink = lbp3010_gpio_blink,
		.gpio_blink_size = ARRAY_SIZE(lbp3010_gpio_blink)
	},
	.get_status = capt_get_xstatus_only,
	.wait_ready = capt_wait_xready_only,
};

static struct lbp2900_ops_s lbp6020_ops = {
	.ops = {
		.job_prologue = lbp6000_job_prologue,
		.job_epilogue = lbp6000_job_epilogue,
		.page_setup = lbp2900_page_setup,
		.page_prologue = lbp2900_page_prologue,
		.page_epilogue = lbp6000_page_epilogue,
		.compress_band = ops_compress_band_hiscoa,
		.send_band = ops_send_band_hiscoa,
		.cancel_cleanup = lbp3010_cancel_cleanup,
		.wait_user = lbp3010_wait_user,
		.get_status = capt_get_xstatus_only,
		.is_capt3 = true,
		.capt3_2bpp_at_600 = true,
		.default_devid = 0x09BD,
		.super_smooth = 0x00,
		.gpio_init = lbp3010_gpio_init,
		.gpio_init_size = ARRAY_SIZE(lbp3010_gpio_init),
		.gpio_blink = lbp3010_gpio_blink,
		.gpio_blink_size = ARRAY_SIZE(lbp3010_gpio_blink)
	},
	.get_status = capt_get_xstatus_only,
	.wait_ready = capt_wait_xready_only,
};

register_printer("LBP3010/LBP3018/LBP3050", lbp3010_ops.ops, WORKS);
register_printer("LBP3100/LBP3108/LBP3150", lbp3010_ops.ops, EXPERIMENTAL);
register_printer("LBP6000/LBP6018", lbp6000_ops.ops, WORKS);
register_printer("LBP6020/LBP6020B", lbp6020_ops.ops, WORKS);
