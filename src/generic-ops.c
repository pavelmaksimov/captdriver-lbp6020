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

#include "generic-ops.h"

#include "std.h"
#include "word.h"
#include "hiscoa-common.h"
#include "hiscoa-compress.h"
#include "capt-command.h"
#include "capt-status.h"
#include "printer.h"

#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>

size_t ops_compress_band_hiscoa(struct printer_state_s *state,
		void *band, size_t size,
		const void *pixels, unsigned line_size, unsigned num_lines, unsigned last_band_page_end)
{
	unsigned eob = (state && state->ops && state->ops->is_capt3) ? 0 : last_band_page_end;
	return hiscoa_compress_band(band, size, pixels, line_size, num_lines,
					eob, &hiscoa_default_params);
}

static const struct capt_status_s *ops_poll_status(struct printer_state_s *state)
{
	if (state && state->ops && state->ops->get_status)
		return state->ops->get_status();
	return capt_get_status();
}

void ops_send_band_hiscoa(struct printer_state_s *state, const void *data, size_t size)
{
	const uint8_t *pdata = (const uint8_t *) data;
	const struct capt_status_s *status;
	int buflevel_slots;
	int chunks_since_poll = 0;
	int poll_interval;
	unsigned pipage = state->ipage - state->printer_page_offset;

	/* Determine chunk size limit from GetPrinterInfo Blk; default 65520 for LBP3000.
	 * Also cap at 0xFF00 (65280) for safety with the USB framing layer. */
	size_t chunk_max = state->printer_blk ? (size_t)state->printer_blk : 65520;
	if (chunk_max > 0xFF00)
		chunk_max = 0xFF00;

	/* CAPT 3.0 slot-tracked streaming (exact captmoncnabf C_Send::SendImageQueue 0x080a1346):
	 * Each 0xC0A0 packet consumes 1 of the printer's 15 BufLevel slots (s[4..5] & 0x0F).
	 * Decrement free_buf_slots locally before every 0xC0A0 send and NEVER send a 0xC0A0
	 * packet when free_buf_slots == 0 (doing so stalls USB Bulk-OUT before A0A8/E0A7!).
	 * When free_buf_slots reaches 0, poll 0xA0A8 and fire StartPrint(target_page) if
	 * StartedPage >= target_page so the engine drains slots while remaining blocks stream. */
	if (state->ops->is_capt3) {
		uint16_t target_page = state->capt3_page_num ? state->capt3_page_num : (uint16_t)pipage;
		if (state->page_aborted || capt_cancel_requested)
			return;
		while (size) {
			size_t send = size > chunk_max ? chunk_max : size;
			if (state->free_buf_slots <= 0) {
				int wait_iters = 0;
				while (1) {
					if (capt_cancel_requested)
						return;
					status = ops_poll_status(state);
					if (FLAG(status, CAPT_FL_OFFLINE) ||
					    (status->xstat_eng & (CAPT_ENG_JAM | CAPT_ENG_DOOR_OPEN | CAPT_ENG_NO_CARTRIDGE | CAPT_ENG_SLEEP))) {
						fprintf(stderr, "WARNING: CAPT: engine offline/stopped during video stream (Bas=0x%04x Cnt=0x%02x Pap=0x%02x Eng=0x%04x)\n",
							status->status[0], status->xstat_cnt, status->xstat_pap, status->xstat_eng);
						state->page_aborted = true;
						return;
					}
					buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
					if (buflevel_slots > 0 && !FLAG(status, CAPT_FL_ERROR)) {
						state->free_buf_slots = buflevel_slots;
						break;
					}
					if (buflevel_slots == 0 && !state->startprint_sent &&
					    target_page > 0 && status->page_decoding >= target_page &&
					    !FLAG(status, CAPT_FL_CMD_BUSY)) {
						uint8_t spbuf[2] = { LO(target_page), HI(target_page) };
						fprintf(stderr, "WARNING: CAPT: streaming StartPrint(%u) at block %u (BufLevel=0)\n",
							target_page, state->isend + 1);
						capt_sendrecv(CAPT_START_PRINT, spbuf, 2, NULL, 0);
						state->startprint_sent = true;
					}
					if (++wait_iters > 600) {
						fprintf(stderr, "ERROR: CAPT: timed out waiting for buffer slot (Bas=0x%04x Buf=%d)\n",
							status->status[0], buflevel_slots);
						state->page_aborted = true;
						return;
					}
					usleep(50000);
				}
			}
			capt_send(CAPT_IC_VIDEO_DATA, pdata, send);
			state->free_buf_slots -= 1;
			state->isend += 1;
			pdata += send;
			size -= send;
		}
		return;
	}

	/* Read initial BufLevel using model-appropriate status command
	 * (CAPT 3.0 models do NOT implement 0xE0A0 GetBasicStatus; they use 0xA0A8). */
	status = ops_poll_status(state);
	buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
	fprintf(stderr, "DEBUG: CAPT: IC_VIDEO_DATA start, size=%u, chunk_max=%u, buflevel=%d\n",
		(unsigned)size, (unsigned)chunk_max, buflevel_slots);

	while (size) {
		size_t send = chunk_max;
		if (send > size)
			send = size;

		/* BufLevel-based back-pressure (protocol §2.18, §9 note 3).
		 * BufLevel == 0 means the printer buffer is completely full. */
		if (buflevel_slots == 0) {
			if (size > 0 && !state->startprint_sent) {
				uint8_t spbuf[2] = { LO(pipage), HI(pipage) };
				for (int w = 0; w < 20 && status->page_decoding != pipage; w++) {
					status = capt_get_xstatus_only();
					usleep(50000);
				}
				if (status->page_decoding == pipage) {
					fprintf(stderr, "DEBUG: CAPT: streaming mode: BufLevel=0, sending StartPrint(%u)\n",
						pipage);
					capt_sendrecv(CAPT_START_PRINT, spbuf, 2, NULL, 0);
					state->startprint_sent = true;
				}
			}
			{
				uint8_t prev_byte1 = (uint8_t)(status->status[0] & 0xFF);
				do {
					usleep(20000);
					status = ops_poll_status(state);
					buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
					if (!state->ops->is_capt3) {
						uint8_t cur_byte1 = (uint8_t)(status->status[0] & 0xFF);
						if (cur_byte1 != prev_byte1) {
							prev_byte1 = cur_byte1;
							status = capt_get_xstatus_only();
							buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
							if (FLAG(status, CAPT_FL_NEED_INPUT_STATUS))
								capt_sendrecv(CAPT_GET_INPUT_STATUS, NULL, 0, NULL, 0);
						}
					}
				} while (buflevel_slots == 0);
			}
			chunks_since_poll = 0;
		}

		capt_send(CAPT_IC_VIDEO_DATA, pdata, send);
		pdata += send;
		size -= send;
		state->isend += 1;
		chunks_since_poll++;

		if (buflevel_slots >= 15)
			poll_interval = 5;
		else if (buflevel_slots >= 8)
			poll_interval = 2;
		else
			poll_interval = 1;

		if (chunks_since_poll >= poll_interval) {
			status = ops_poll_status(state);
			buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
			if (!state->ops->is_capt3) {
				if (FLAG(status, CAPT_FL_XSTATUS_CHANGED))
					capt_get_xstatus_only();
				if (FLAG(status, CAPT_FL_NEED_INPUT_STATUS))
					capt_sendrecv(CAPT_GET_INPUT_STATUS, NULL, 0, NULL, 0);
			}
			chunks_since_poll = 0;
		}
	}

	if (buflevel_slots == 0 && !state->startprint_sent) {
		uint8_t spbuf[2] = { LO(pipage), HI(pipage) };
		for (int w = 0; w < 20 && status->page_decoding != pipage; w++) {
			status = capt_get_xstatus_only();
			usleep(50000);
		}
		if (status->page_decoding == pipage) {
			fprintf(stderr, "DEBUG: CAPT: streaming mode (post-loop): BufLevel=0, sending StartPrint(%u)\n",
				pipage);
			capt_sendrecv(CAPT_START_PRINT, spbuf, 2, NULL, 0);
			state->startprint_sent = true;
		} else {
			fprintf(stderr, "WARNING: CAPT: BufLevel=0 after all chunks sent, but Start=%u != page=%u, cannot send StartPrint\n",
				status->page_decoding, pipage);
		}
	}

	if (buflevel_slots == 0) {
		uint8_t prev_byte1 = (uint8_t)(status->status[0] & 0xFF);
		do {
			usleep(20000);
			status = ops_poll_status(state);
			buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
			if (!state->ops->is_capt3) {
				uint8_t cur_byte1 = (uint8_t)(status->status[0] & 0xFF);
				if (cur_byte1 != prev_byte1) {
					prev_byte1 = cur_byte1;
					status = capt_get_xstatus_only();
					buflevel_slots = CAPT_BUFLEVEL_SLOTS(status->buf_level);
					if (FLAG(status, CAPT_FL_NEED_INPUT_STATUS))
						capt_sendrecv(CAPT_GET_INPUT_STATUS, NULL, 0, NULL, 0);
				}
			}
		} while (buflevel_slots == 0);
	}

	fprintf(stderr, "DEBUG: CAPT: IC_VIDEO_DATA done, streaming=%d, buflevel=%d\n",
		(int)state->startprint_sent, buflevel_slots);
}
