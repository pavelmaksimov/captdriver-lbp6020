#!/usr/bin/env python3
"""Self-contained offline CAPT 3.0 protocol & raster test for Canon LBP6020.

Requires only Python 3 stdlib and libcups.so.2 (already required by rastertocapt).
Run after ./build.sh:
    python3 tests/test_capt3_protocol.py
"""

import ctypes
import ctypes.util
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_BIN = os.path.join(REPO_ROOT, "rastertocapt")
IEEE_ID = b"MFG:Canon;MDL:LBP6020;CMD:CAPT;VER:3.1;CLS:PRINTER;DES:Canon LBP6020;"


def load_libcups():
    name = ctypes.util.find_library("cups") or "libcups.so.2"
    lib = ctypes.CDLL(name)
    lib.cupsRasterOpen.argtypes = [ctypes.c_int, ctypes.c_int]
    lib.cupsRasterOpen.restype = ctypes.c_void_p
    lib.cupsRasterWriteHeader2.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    lib.cupsRasterWriteHeader2.restype = ctypes.c_uint
    lib.cupsRasterWritePixels.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint]
    lib.cupsRasterWritePixels.restype = ctypes.c_uint
    lib.cupsRasterClose.argtypes = [ctypes.c_void_p]
    return lib


def write_synthetic_a4_2page_raster(ras_path: str, dense: bool = False) -> None:
    """Create a 2-page A4 600x600 DPI 2-bpp CUPS v2 raster matching CanonLBP-6020.ppd."""
    lib = load_libcups()
    CUPS_RASTER_WRITE = 1
    width_px = 4736
    height_px = 6778
    bpl = 1184  # 4736 px * 2 bpp / 8 = 1184 bytes (mod 4 == 0)

    hdr = bytearray(1796)
    # Exact struct cups_page_header2_s offsets (sizeof == 1796):
    struct.pack_into("=II", hdr, 276, 600, 600)
    struct.pack_into("=IIII", hdr, 284, 14, 14, 582, 828)
    struct.pack_into("=II", hdr, 352, 595, 842)
    struct.pack_into("=IIIIIIII", hdr, 372, width_px, height_px, 0, 2, 2, bpl, 0, 3)
    struct.pack_into("=I", hdr, 408, 70)  # cupsRowCount = 70 lines/band
    struct.pack_into("=ff", hdr, 428, 595.28, 841.89)  # cupsPageSize[2]
    struct.pack_into("=ffff", hdr, 436, 14.16, 14.37, 582.49, 827.73)  # cupsImagingBBox[4]
    struct.pack_into("=I", hdr, 456, 7)  # cupsInteger[1] darkness = 7
    hdr[1732:1734] = b"A4"  # cupsPageSizeName[64]

    fd = os.open(ras_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    ras = lib.cupsRasterOpen(fd, CUPS_RASTER_WRITE)
    assert ras, "cupsRasterOpen failed"
    hdr_buf = (ctypes.c_char * 1796).from_buffer(hdr)

    border_row = bytearray(bpl)
    border_row[10 : bpl - 10] = b"\xFF" * (bpl - 20)
    empty_row = bytes(bpl)

    for _page_idx in range(2):
        assert lib.cupsRasterWriteHeader2(ras, hdr_buf) == 1
        for y in range(height_px):
            if dense:
                row = os.urandom(128) + (b"\x00" * (bpl - 128))
            elif y in (20, 21, height_px - 22, height_px - 21) or (y % 400 == 0):
                row = bytes(border_row)
            else:
                row = empty_row
            assert lib.cupsRasterWritePixels(ras, row, bpl) == bpl

    lib.cupsRasterClose(ras)
    os.close(fd)


class MockCapt3Printer:
    """Stateful CAPT 3.0 LBP6020 mock modeling the 7-slot CAPTJob# firmware table."""

    def __init__(
        self,
        *,
        max_job_slots: int = 7,
        max_buf_slots: int = 15,
        page_decoding: int = 5,
        page_printing: int = 1,
        page_out: int = 0,
        page_completed: int = 0,
        startprint_count: int = 3,
        sleeping: bool = True,
        offline: bool = True,
        uninit1: bool = True,
        notready_polls: int = 2,
        eng_override: int | None = None,
        always_fail_reserve_0x85: bool = False,
        initial_open_jobs: list[int] | None = None,
        next_job_id: int = 1,
    ) -> None:
        self.max_job_slots = max_job_slots
        self.max_buf_slots = max_buf_slots
        self.buf_slots = max_buf_slots
        self.page_decoding = page_decoding
        self.page_printing = page_printing
        self.page_out = page_out
        self.page_completed = page_completed
        self.startprint_count = startprint_count
        self.sleeping = sleeping
        self.wake_polls = 0
        self.offline = offline
        self.uninit1 = uninit1
        self.notready_polls = notready_polls
        self.eng_override = eng_override
        self.always_fail_reserve_0x85 = always_fail_reserve_0x85

        self.open_jobs: dict[int, bool] = {}
        if initial_open_jobs:
            for jid in initial_open_jobs:
                self.open_jobs[jid] = True
        self.next_job_id = next_job_id
        self.reserved = False
        self.reserved_job = 0
        self.cur_page_started_print = False

    def _alloc_job_id(self) -> int:
        while self.next_job_id == 0 or self.next_job_id in self.open_jobs:
            self.next_job_id = (self.next_job_id + 1) & 0xFFFF
        jid = self.next_job_id
        self.next_job_id = (self.next_job_id + 1) & 0xFFFF
        return jid

    def _current_xstat_job(self) -> int:
        if self.reserved:
            return self.reserved_job
        if self.open_jobs:
            return next(iter(self.open_jobs))
        return 0

    def run_job(self, rastertocapt_bin: str, ras_path: str, job_num: int = 1) -> dict:
        prn_out_r, prn_out_w = os.pipe()
        prn_bc_r, prn_bc_w = os.pipe()
        sc_parent, sc_child = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)

        def sidechannel_worker():
            while True:
                try:
                    hdr = sc_parent.recv(4)
                except OSError:
                    break
                if not hdr or len(hdr) < 4:
                    break
                cmd, _status, dlen = struct.unpack(">BBH", hdr)
                if dlen:
                    _ = sc_parent.recv(dlen)
                if cmd == 4:  # CUPS_SC_CMD_GET_DEVICE_ID
                    sc_parent.sendall(struct.pack(">BBH", cmd, 1, len(IEEE_ID)) + IEEE_ID)
                elif cmd == 3:  # CUPS_SC_CMD_GET_BIDI
                    sc_parent.sendall(struct.pack(">BBH", cmd, 1, 1) + b"\x01")
                else:
                    sc_parent.sendall(struct.pack(">BBH", cmd, 1, 0))

        threading.Thread(target=sidechannel_worker, daemon=True).start()

        sc_child_fd = sc_child.fileno()
        if sc_child_fd == 3:
            sc_child_fd = os.dup(sc_child_fd)

        def pass_fds_setup():
            if prn_bc_r != 3:
                os.dup2(prn_bc_r, 3)
            if sc_child_fd != 4:
                os.dup2(sc_child_fd, 4)

        log_f = tempfile.TemporaryFile()
        proc = subprocess.Popen(
            [rastertocapt_bin, str(job_num), "tester", f"test-job-{job_num}", "1", "", ras_path],
            stdin=subprocess.DEVNULL,
            stdout=prn_out_w,
            stderr=log_f,
            pass_fds=tuple({3, 4, prn_bc_r, sc_child_fd}),
            preexec_fn=pass_fds_setup,
        )
        os.close(prn_out_w)
        os.close(prn_bc_r)
        if sc_child_fd != sc_child.fileno():
            os.close(sc_child_fd)
        sc_child.close()

        stats = {
            "go_online_count": 0,
            "streamed_startprint": False,
            "c0a0_packets": 0,
            "d0a0_records": [],
            "reserve_calls": [],
            "job_info_events": [],
            "release_events": [],
            "cmd_sequence": [],
            "free_poll_after_release": False,
            "unreserved_cmds": [],
            "unreserved_data_cmds": [],
            "rc": None,
            "stderr": "",
        }
        awaiting_free_poll = False

        def read_exact(fd, n):
            buf = bytearray()
            while len(buf) < n:
                chunk = os.read(fd, n - len(buf))
                if not chunk:
                    return bytes(buf)
                buf.extend(chunk)
            return bytes(buf)

        def send_reply(cmd_u16, payload: bytes):
            os.write(prn_bc_w, struct.pack("<HH", cmd_u16, 4 + len(payload)) + payload)

        try:
            while True:
                hdr = read_exact(prn_out_r, 4)
                if not hdr:
                    break
                cmd, plen = struct.unpack("<HH", hdr)
                body = read_exact(prn_out_r, plen - 4) if plen > 4 else b""
                assert len(body) == plen - 4

                if cmd == 0xE0A0:
                    raise AssertionError("0xE0A0 (GetBasicStatus) is unsupported on CAPT 3.0 LBP6020")
                elif cmd == 0xA1A1:
                    send_reply(
                        0xA1A1,
                        bytes([0x00, 0x0B, 0xBD, 0x09, 0x01, 0x01, 0xF0, 0xFF, 0x40, 0x00, 0x00, 0x00]),
                    )
                elif cmd == 0xA0A8:
                    if self.wake_polls > 0:
                        self.wake_polls -= 1
                        if self.wake_polls == 0:
                            self.sleeping = False
                    if self.cur_page_started_print and self.buf_slots < self.max_buf_slots:
                        self.buf_slots = self.max_buf_slots
                    is_notready = self.sleeping or (self.notready_polls > 0)
                    if not self.sleeping and self.notready_polls > 0:
                        self.notready_polls -= 1
                    if awaiting_free_poll and not self.reserved:
                        stats["free_poll_after_release"] = True
                    xstat = bytearray(88)
                    xstat[0] = (
                        (0x00 if self.reserved else 0x01)
                        | (0x02 if is_notready else 0x00)
                        | (0x10 if self.offline else 0x00)
                        | (0x20 if self.uninit1 else 0x00)
                    )
                    xstat[1] = 0xBC if self.reserved else 0xBF
                    xstat[4] = self.buf_slots
                    xstat[10] = 0x80
                    if self.eng_override is not None:
                        eng_val = self.eng_override
                    else:
                        eng_val = 0x8000 if self.sleeping else 0x0000
                    struct.pack_into("<H", xstat, 12, eng_val)
                    struct.pack_into(
                        "<HHHH",
                        xstat,
                        14,
                        self.page_decoding,
                        self.page_printing,
                        self.page_out,
                        self.page_completed,
                    )
                    struct.pack_into("<H", xstat, 28, self._current_xstat_job())
                    struct.pack_into("<H", xstat, 34, self.startprint_count)
                    send_reply(0xA0A8, bytes(xstat))
                elif cmd == 0xA0A1:
                    send_reply(0xA0A1, bytes([0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00]))
                elif cmd == 0xA2A0:
                    req_job = struct.unpack_from("<H", body, 0)[0] if len(body) >= 2 else 0
                    if self.always_fail_reserve_0x85:
                        stats["reserve_calls"].append((req_job, 0x85, 0))
                        send_reply(0xA2A0, struct.pack("<HH", 0x0085, 0))
                    elif req_job == 0:
                        if len(self.open_jobs) >= self.max_job_slots:
                            stats["reserve_calls"].append((req_job, 0x85, 0))
                            send_reply(0xA2A0, struct.pack("<HH", 0x0085, 0))
                        else:
                            jid = self._alloc_job_id()
                            self.reserved = True
                            self.reserved_job = jid
                            self.open_jobs[jid] = True
                            awaiting_free_poll = False
                            stats["reserve_calls"].append((req_job, 0x00, jid))
                            send_reply(0xA2A0, struct.pack("<HH", 0x0000, jid))
                    else:
                        if req_job in self.open_jobs:
                            self.reserved = True
                            self.reserved_job = req_job
                            awaiting_free_poll = False
                            stats["reserve_calls"].append((req_job, 0x00, req_job))
                            send_reply(0xA2A0, struct.pack("<HH", 0x0000, req_job))
                        else:
                            stats["reserve_calls"].append((req_job, 0x85, 0))
                            send_reply(0xA2A0, struct.pack("<HH", 0x0085, 0))
                elif cmd == 0xE0BA:
                    assert self.reserved, "SetPowerDown (0xE0BA) sent BEFORE ReserveUnit (0xA2A0)!"
                    assert body == b"\x01\x00"
                    if self.sleeping:
                        self.wake_polls = 2
                        self.notready_polls = 1
                    send_reply(cmd, b"\x00\x00")
                elif cmd == 0xE0A4:
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        if self.eng_override != 0x4000:
                            self.notready_polls = 2
                        self.buf_slots = self.max_buf_slots
                        send_reply(cmd, b"\x00\x00")
                elif cmd == 0xE1A1:
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        assert len(body) == 72, f"Expected 72-byte SetJobInfo2 payload, got {len(body)}"
                        page_val = struct.unpack_from("<H", body, 4)[0]
                        flag = body[16]
                        jid = struct.unpack_from("<H", body, 18)[0]
                        tz1, tz2 = struct.unpack_from("<hh", body, 20)
                        year = struct.unpack_from("<H", body, 24)[0]
                        month = body[26]
                        dst = body[31]
                        stats["job_info_events"].append(
                            {
                                "job": jid,
                                "flag": flag,
                                "page": page_val,
                                "year": year,
                                "month": month,
                                "dst": dst,
                                "tz1": tz1,
                                "tz2": tz2,
                            }
                        )
                        stats["cmd_sequence"].append(("E1A1", jid, flag, page_val))
                        # Only COMPLETE (3), ABORT (4), CLEANUP (5) close CAPTJob#.
                        # SENDCOMPLETE (6) leaves the firmware job slot open.
                        if flag in (3, 4, 5):
                            self.open_jobs.pop(jid, None)
                        send_reply(cmd, b"\x00\x00")
                elif cmd in (0xE1A2, 0xE0A2, 0xE0A3, 0xE1AA, 0xE1B6):
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        send_reply(cmd, b"\x00\x00")
                elif cmd == 0xE0A9:
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        rel_job = struct.unpack_from("<H", body, 0)[0] if len(body) >= 2 else 0
                        self.reserved = False
                        self.reserved_job = 0
                        awaiting_free_poll = True
                        stats["release_events"].append(rel_job)
                        stats["cmd_sequence"].append(("E0A9", rel_job))
                        send_reply(cmd, b"\x00\x00")
                elif cmd == 0xE0A6:
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        self.offline = True
                        send_reply(cmd, b"\x00\x00")
                elif cmd == 0xE0A5:
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        assert not self.sleeping and self.notready_polls == 0 and len(body) == 16
                        (start_pg,) = struct.unpack_from("<H", body, 4)
                        self.offline = False
                        self.uninit1 = True  # Real CAPT 3.0 keeps bit 0x20 set while online (Bas=0xBC20)
                        stats["go_online_count"] += 1
                        self.page_decoding = (
                            self.page_printing
                        ) = self.page_out = self.page_completed = self.startprint_count = start_pg
                        send_reply(cmd, b"\x00\x00")
                elif cmd == 0xD0A9:
                    if not self.reserved:
                        stats["unreserved_data_cmds"].append(cmd)
                        proc.kill()
                        break
                    assert not self.sleeping and not self.offline and self.notready_polls == 0
                    pos = 0
                    while pos < len(body):
                        scmd, splen = struct.unpack_from("<HH", body, pos)
                        sbody = body[pos + 4 : pos + splen]
                        if scmd == 0xD0A0:
                            stats["d0a0_records"].append(sbody)
                        elif scmd == 0xD0A2:
                            self.page_decoding += 1
                            self.cur_page_started_print = False
                        pos += splen
                elif cmd == 0xC0A0:
                    if not self.reserved:
                        stats["unreserved_data_cmds"].append(cmd)
                        proc.kill()
                        break
                    assert not self.sleeping and not self.offline
                    assert self.buf_slots > 0, "DEADLOCK: 0xC0A0 sent when BufLevel == 0!"
                    assert len(body) <= 0xFF00
                    self.buf_slots -= 1
                    stats["c0a0_packets"] += 1
                elif cmd == 0xC0A4:
                    if self.cur_page_started_print:
                        stats["streamed_startprint"] = True
                elif cmd == 0xE0A7:
                    if not self.reserved:
                        stats["unreserved_cmds"].append(cmd)
                        send_reply(cmd, b"\x88\x00")
                    else:
                        (sp_page,) = struct.unpack("<H", body)
                        assert sp_page == self.page_decoding
                        self.cur_page_started_print = True
                        self.buf_slots = self.max_buf_slots
                        self.page_printing = (
                            self.page_out
                        ) = self.page_completed = self.startprint_count = sp_page
                        send_reply(0xE0A7, b"\x00\x00")
                else:
                    raise AssertionError(f"Unhandled opcode 0x{cmd:04X}")
        finally:
            try:
                stats["rc"] = proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                stats["rc"] = proc.wait(timeout=5)
            log_f.seek(0)
            stats["stderr"] = log_f.read().decode(errors="replace")
            log_f.close()
            os.close(prn_out_r)
            os.close(prn_bc_w)
            sc_parent.close()

        return stats


def _assert_d0a0_pages(d0a0_records: list[bytes]) -> None:
    assert len(d0a0_records) == 2
    for d0 in d0a0_records:
        assert len(d0) == 68
        model_id = struct.unpack_from("<H", d0, 2)[0]
        margin_h, margin_w, line_size, img_height, paper_w, paper_h = struct.unpack_from("<HHHHHH", d0, 22)
        assert model_id == 0x09BD
        assert d0[13] == 0x11 and d0[16] == 2 and d0[18] == 0 and d0[54] == 0x40
        assert (margin_h, margin_w, line_size, img_height, paper_w, paper_h) == (
            118,
            118,
            1184,
            6778,
            4960,
            7014,
        )


def _assert_clean_job_close(stats: dict, job_id: int) -> None:
    complete_events = [e for e in stats["job_info_events"] if e["job"] == job_id and e["flag"] == 3]
    assert complete_events, f"Job {job_id} did not send SetJobInfo2(flag=3): {stats['job_info_events']}"
    ev = complete_events[-1]
    assert ev["page"] == 2, f"Expected per-job page=2 in SetJobInfo2(3), got {ev}"
    assert ev["year"] >= 2020, f"Expected full year >= 2020 in SetJobInfo2(3), got {ev}"
    assert 1 <= ev["month"] <= 12, f"Expected 1-indexed month in SetJobInfo2(3), got {ev}"
    assert ev["dst"] in (0x02, 0x03), f"Expected DST byte 0x02/0x03 in SetJobInfo2(3), got {ev}"

    seq = stats["cmd_sequence"]
    idx_close = max(i for i, item in enumerate(seq) if item == ("E1A1", job_id, 3, 2))
    idx_rel = max(i for i, item in enumerate(seq) if item == ("E0A9", job_id))
    assert idx_close < idx_rel, f"Expected ReleaseUnit({job_id}) after SetJobInfo2(3): {seq}"
    assert stats["free_poll_after_release"], "Expected 0xA0A8 poll confirming PRINTER_FREE after ReleaseUnit"


def run_scenario(rastertocapt_bin: str, ras_path: str, mode: str) -> None:
    if mode == "already_online":
        printer = MockCapt3Printer(
            page_decoding=7,
            page_printing=7,
            page_out=7,
            page_completed=7,
            startprint_count=7,
            sleeping=False,
            offline=False,
            uninit1=True,
            notready_polls=0,
        )
        expected_go_online = 0
    elif mode == "door_open":
        printer = MockCapt3Printer(
            page_decoding=0,
            page_printing=0,
            page_out=0,
            page_completed=0,
            startprint_count=0,
            sleeping=False,
            offline=True,
            uninit1=True,
            notready_polls=9999,
            eng_override=0x4000,
        )
        expected_go_online = None
    elif mode == "tight_15slot_stream":
        printer = MockCapt3Printer(max_buf_slots=2)
        expected_go_online = 1
    else:
        printer = MockCapt3Printer()
        expected_go_online = 1

    stats = printer.run_job(rastertocapt_bin, ras_path)

    if mode == "door_open":
        assert stats["rc"] == 1
        assert len(stats["d0a0_records"]) == 0
        assert stats["c0a0_packets"] == 0
        assert not printer.reserved
        assert len(printer.open_jobs) == 0, f"door_open leaked open job slots: {printer.open_jobs}"
        print("[PASS] door_open: refused GoOnline cleanly, 0 video packets sent, unit & job slot released")
        return

    assert stats["rc"] == 0, f"rastertocapt exited {stats['rc']}:\n{stats['stderr']}"
    assert not printer.reserved
    assert not stats["unreserved_data_cmds"], f"Data sent while unreserved: {stats['unreserved_data_cmds']}"
    assert stats["go_online_count"] == expected_go_online
    _assert_d0a0_pages(stats["d0a0_records"])
    job_id = stats["reserve_calls"][-1][2]
    _assert_clean_job_close(stats, job_id)
    assert len(printer.open_jobs) == 0, f"{mode} leaked open job slots: {printer.open_jobs}"

    if mode == "tight_15slot_stream":
        assert stats["streamed_startprint"], "Expected mid-page StartPrint when BufLevel slots hit 0"
    print(f"[PASS] {mode}: 2 A4 pages (2 bpp, LineSize=1184), {stats['c0a0_packets']} C0A0 block(s), GoOnline={stats['go_online_count']}")


def run_consecutive_10_jobs(rastertocapt_bin: str, ras_path: str) -> None:
    printer = MockCapt3Printer(max_job_slots=7)
    for i in range(1, 11):
        stats = printer.run_job(rastertocapt_bin, ras_path, job_num=i)
        assert stats["rc"] == 0, f"Job {i}/10 exited {stats['rc']}:\n{stats['stderr']}"
        assert not printer.reserved, f"Job {i}/10 left printer reserved"
        assert not stats["unreserved_data_cmds"], f"Job {i}/10 sent data while unreserved"
        assert not stats["unreserved_cmds"], f"Job {i}/10 sent commands while unreserved: {stats['unreserved_cmds']}"
        expected_go_online = 1 if i == 1 else 0
        assert stats["go_online_count"] == expected_go_online, (
            f"Job {i}/10 expected GoOnline={expected_go_online}, got {stats['go_online_count']}"
        )
        _assert_d0a0_pages(stats["d0a0_records"])
        job_id = stats["reserve_calls"][-1][2]
        _assert_clean_job_close(stats, job_id)
        assert len(printer.open_jobs) == 0, f"Job {i}/10 leaked open job slots: {printer.open_jobs}"
        assert printer.page_completed == 2 * i, f"Job {i}/10 expected hw page_completed={2 * i}, got {printer.page_completed}"
    print("[PASS] consecutive_10_jobs: 10/10 jobs printed (20 cumulative pages), 0 leaked job slots")


def run_reserve_0x85_fail_fast(rastertocapt_bin: str, ras_path: str) -> None:
    printer = MockCapt3Printer(
        sleeping=False,
        offline=False,
        notready_polls=0,
        page_decoding=8,
        page_printing=8,
        page_out=8,
        page_completed=8,
        startprint_count=8,
        always_fail_reserve_0x85=True,
    )
    stats = printer.run_job(rastertocapt_bin, ras_path, job_num=37)
    assert stats["rc"] == 1, f"Expected exit 1 on ReserveUnit=0x85, got {stats['rc']}:\n{stats['stderr']}"
    assert not stats["unreserved_data_cmds"], f"Sent data commands while unreserved: {stats['unreserved_data_cmds']}"
    forbidden = {0xE0A5, 0xE0A7, 0xE1A1, 0xE0A9, 0xD0A9, 0xC0A0}
    hit = sorted(set(stats["unreserved_cmds"]) & forbidden)
    assert not hit, f"Sent forbidden unreserved commands after ReserveUnit=0x85: {[hex(c) for c in hit]}"
    assert stats["release_events"] == [], f"Unexpected ReleaseUnit after failed ReserveUnit: {stats['release_events']}"
    assert len(stats["d0a0_records"]) == 0 and stats["c0a0_packets"] == 0
    print("[PASS] reserve_0x85_fail_fast: aborted cleanly with exit 1 and 0 unreserved print commands")


def run_reserve_0x85_reap_stale(rastertocapt_bin: str, ras_path: str) -> None:
    printer = MockCapt3Printer(
        max_job_slots=7,
        sleeping=False,
        offline=False,
        notready_polls=0,
        page_decoding=8,
        page_printing=8,
        page_out=8,
        page_completed=8,
        startprint_count=8,
        initial_open_jobs=[1, 2, 3, 4, 5, 6, 7],
        next_job_id=8,
    )
    stats = printer.run_job(rastertocapt_bin, ras_path, job_num=37)
    assert stats["rc"] == 0, f"reserve_0x85_reap_stale exited {stats['rc']}:\n{stats['stderr']}"
    assert not printer.reserved
    assert not stats["unreserved_data_cmds"], f"Data sent while unreserved: {stats['unreserved_data_cmds']}"
    assert not stats["unreserved_cmds"], f"Commands sent while unreserved: {stats['unreserved_cmds']}"

    cleanup_events = [e for e in stats["job_info_events"] if e["flag"] == 5]
    assert cleanup_events, f"Expected stale-job cleanup SetJobInfo2(flag=5), got {stats['job_info_events']}"
    ev = cleanup_events[0]
    assert ev["job"] == 1 and ev["page"] == 0, f"Unexpected stale cleanup event: {ev}"
    assert ev["year"] == 0 and ev["month"] == 0 and ev["dst"] == 0 and ev["tz1"] == 0 and ev["tz2"] == 0, (
        f"Expected zero_time in stale cleanup SetJobInfo2(5): {ev}"
    )
    assert 1 not in printer.open_jobs, f"Stale job 1 still open: {printer.open_jobs}"
    assert 8 in [r[2] for r in stats["reserve_calls"] if r[1] == 0x00], f"Expected ReserveUnit(0) -> 8: {stats['reserve_calls']}"
    _assert_d0a0_pages(stats["d0a0_records"])
    _assert_clean_job_close(stats, 8)
    assert 8 not in printer.open_jobs and len(printer.open_jobs) == 6
    print("[PASS] reserve_0x85_reap_stale: reaped stale job 1 with JobFlag=5, printed & closed job 8 cleanly")


def main() -> None:
    r2c = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN
    assert os.path.isfile(r2c), f"Binary not found: {r2c} (run ./build.sh first)"
    with tempfile.TemporaryDirectory() as tmp:
        ras_clean = os.path.join(tmp, "a4_clean.ras")
        ras_dense = os.path.join(tmp, "a4_dense.ras")
        write_synthetic_a4_2page_raster(ras_clean, dense=False)
        write_synthetic_a4_2page_raster(ras_dense, dense=True)
        run_scenario(r2c, ras_clean, "cold_sleep")
        run_scenario(r2c, ras_clean, "already_online")
        run_scenario(r2c, ras_dense, "tight_15slot_stream")
        run_scenario(r2c, ras_clean, "door_open")
        run_consecutive_10_jobs(r2c, ras_clean)
        run_reserve_0x85_fail_fast(r2c, ras_clean)
        run_reserve_0x85_reap_stale(r2c, ras_clean)
    print("All CAPT 3.0 LBP6020 protocol tests PASSED.")


if __name__ == "__main__":
    main()
