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

#include "paper.h"
#include "printer.h"
#include <cups/raster.h>
#include <stdio.h>
#include <string.h>

struct canon_psize_s {
	const char *name;
	unsigned width_600;
	unsigned height_600;
};

/* Exact 600 DPI paper pixel dimensions from Canon libcaptfilter tPSizeTbl */
static const struct canon_psize_s canon_psizes[] = {
	{ "A4",        4960, 7014 },
	{ "A5",        3496, 4960 },
	{ "B5",        4298, 6070 },
	{ "Executive", 4350, 6300 },
	{ "Legal",     5100, 8400 },
	{ "Letter",    5100, 6600 },
	{ "EnvMonarch",2324, 4500 },
	{ "Monarch",   2324, 4500 },
	{ "Env10",     2474, 5700 },
	{ "Com10",     2474, 5700 },
	{ "EnvDL",     2598, 5196 },
	{ "EnvC5",     3826, 5408 },
	{ "PRC16K",    4606, 6378 },
};

extern const struct printer_ops_s *ops;

void page_set_dims(struct page_dims_s *dims, const struct cups_page_header2_s *header)
{
	const char *size_name = header->cupsPageSizeName[0]
		? header->cupsPageSizeName : header->MediaType;
	unsigned hres = header->HWResolution[0] ? header->HWResolution[0] : 600;
	unsigned vres = header->HWResolution[1] ? header->HWResolution[1] : 600;

	dims->media_type = header->cupsMediaType;
	snprintf(dims->media_size, sizeof(dims->media_size), "%s", size_name);

	dims->paper_width  = ((unsigned)(header->cupsPageSize[0] * hres / 72.0f + 0.5f)) & ~1u;
	dims->paper_height = ((unsigned)(header->cupsPageSize[1] * vres / 72.0f + 0.5f)) & ~1u;

	for (size_t i = 0; i < ARRAY_SIZE(canon_psizes); ++i) {
		size_t nlen = strlen(canon_psizes[i].name);
		if (strncmp(dims->media_size, canon_psizes[i].name, nlen) == 0 &&
		    (dims->media_size[nlen] == '\0' || dims->media_size[nlen] == '.')) {
			dims->paper_width  = (canon_psizes[i].width_600 * hres / 600u) & ~1u;
			dims->paper_height = (canon_psizes[i].height_600 * vres / 600u) & ~1u;
			break;
		}
	}

	dims->toner_save = header->cupsInteger[0];
	dims->ink_k = header->cupsInteger[1];
	dims->manual_duplex = header->cupsInteger[2];
	dims->bits_per_pixel = header->cupsBitsPerPixel ? header->cupsBitsPerPixel : 1;

	unsigned raw_bpl = header->cupsBytesPerLine;
	bool auto_2bpp = (ops && ops->capt3_2bpp_at_600 && vres != 400);
	bool want_2bpp = (capt_job_opts.force_2bpp > 0) ||
			 (capt_job_opts.force_2bpp < 0 && auto_2bpp);
	if (want_2bpp && dims->bits_per_pixel == 1) {
		dims->bits_per_pixel = 2;
		raw_bpl *= 2u;
	}

	/* Canon CAPT3 hardware DMA requires 32-pixel (4-byte) scanline stride
	 * and even line height (SetPageInfo in libcaptfilter.so.1.0.0). */
	dims->line_size = (raw_bpl + 3u) & ~3u;
	dims->num_lines = (header->cupsHeight + 1u) & ~1u;
	dims->band_size = header->cupsRowCount ? header->cupsRowCount : 70;

	int mh = (header->cupsImagingBBox[3] > 0.0f &&
		  header->cupsPageSize[1] > header->cupsImagingBBox[3])
		? (int)((header->cupsPageSize[1] - header->cupsImagingBBox[3]) * vres / 72.0f + 0.5f)
		: 0;
	int mw = (header->cupsImagingBBox[0] > 0.0f)
		? (int)(header->cupsImagingBBox[0] * hres / 72.0f + 0.5f)
		: 0;
	mh += capt_job_opts.offset_y;
	mw += capt_job_opts.offset_x;
	dims->margin_height = mh > 0 ? (unsigned)mh : 0;
	dims->margin_width = mw > 0 ? (unsigned)mw : 0;

	if (dims->paper_height > dims->margin_height &&
	    dims->margin_height + dims->num_lines > dims->paper_height) {
		dims->num_lines = (dims->paper_height - dims->margin_height) & ~1u;
	}

	if (vres == 400)
		dims->media_adapt = 0x81;
	else
		dims->media_adapt = 0x11;
}
