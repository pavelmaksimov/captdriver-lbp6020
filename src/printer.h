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

#pragma once

#include "std.h"
#include <signal.h>

extern volatile sig_atomic_t capt_cancel_requested;

enum printer_support {
	UNSUPPORTED,
	BROKEN,
	EXPERIMENTAL,
	WORKS,
	FULLY,
};

struct page_dims_s;
struct capt_status_s;

struct capt_job_opts_s {
	int d0a0_len;       /* 0 = auto (68 for CAPT3, 40 for CAPT2), or explicit 40/68 */
	int super_smooth;   /* -1 = model default, or 0..2 */
	int force_2bpp;     /* -1 = model auto (1 on LBP6020 @600x600), 0 = off, 1 = on */
	int offset_x;       /* signed MarginW delta in 600 DPI pixels */
	int offset_y;       /* signed MarginH delta in 600 DPI pixels */
};

extern struct capt_job_opts_s capt_job_opts;

struct printer_state_s {
	const struct printer_ops_s *ops;
	unsigned ipage;
	unsigned iband;
	unsigned isend;
	bool sent_job_cont;        /* SetJobInfo2(flag=2) has been sent once */
	uint16_t printer_devid;    /* DevID from GetPrinterInfo (e.g. 0x09bd for LBP6020) */
	uint16_t printer_blk;      /* max IC_VIDEO_DATA chunk size from GetPrinterInfo */
	uint16_t printer_buf;      /* buffer count from GetPrinterInfo */
	bool startprint_sent;      /* StartPrint was already sent in streaming mode */
	bool page_aborted;         /* engine went offline/error mid-page; stop video stream */
	unsigned page_retries;     /* consecutive retry count for current page */
	int free_buf_slots;        /* locally tracked CAPT 3.0 BufLevel slots (0..15) */
	uint8_t paper_sz;          /* paper size byte (for SetLEDStatus NoPaper payload) */
	int pages_printed_before_error; /* pages successfully printed before out-of-paper */
	unsigned printer_page_offset; /* ipage bias after OOP recovery (printer counters reset to 0) */
	uint16_t capt3_page_num;   /* hardware StartedPage counter expected for current CAPT 3.0 page */
};

struct printer_ops_s {
	struct printer_state_s * (*alloc_state) (void);
	void (*free_state) (struct printer_state_s *state);
	void (*job_prologue) (struct printer_state_s *state);
	void (*job_epilogue) (struct printer_state_s *state);
	void (*page_setup) (struct printer_state_s *state,
		struct page_dims_s *dims, unsigned width, unsigned height);
	bool (*page_prologue) (struct printer_state_s *state, const struct page_dims_s *dims);
	bool (*page_epilogue) (struct printer_state_s *state, const struct page_dims_s *dims);
	size_t (*compress_band) (struct printer_state_s *state,
		void *band, size_t size,
		const void *pixels, unsigned line_size, unsigned num_lines, unsigned last_band_page_end);
	void (*send_band) (struct printer_state_s *state, const void *band, size_t size);
	void (*cancel_cleanup) (struct printer_state_s *state);
	void (*wait_user) (struct printer_state_s *state);
	const struct capt_status_s * (*get_status) (void);
	/* CAPT 3.0 extended D0A0 & SuperSmooth settings */
	bool is_capt3;
	bool capt3_2bpp_at_600;
	uint16_t default_devid;
	uint8_t super_smooth;
	/* GPIO LED control data (pointer to byte arrays) */
	const uint8_t *gpio_init;
	const uint8_t gpio_init_size;
	const uint8_t *gpio_blink;
	const uint8_t gpio_blink_size;
};

const struct printer_ops_s *printer_detect(void);

void cancel_job(int sig);

void __printer_register_ops(const char *name, const struct printer_ops_s *ops,
		enum printer_support status);

#define ___concat(text, line) text##line
#define __printer_register_func(line) \
	___concat(static void __register_printer_, line)(void)

#define register_printer(mdl, ops, status) \
	__attribute__((constructor(150))) \
	__printer_register_func(__LINE__) \
	{ __printer_register_ops(mdl, &ops, status); } \
	__printer_register_func(__LINE__)
