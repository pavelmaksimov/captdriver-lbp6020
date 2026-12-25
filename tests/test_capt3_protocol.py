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

    for page_idx in range(2):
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


def run_scenario(rastertocapt_bin: str, ras_path: str, mode: str) -> None:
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
        [rastertocapt_bin, "1", "tester", "test-job", "1", "", ras_path],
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

    if mode == "already_online":
        page_decoding = page_printing = page_out = page_completed = startprint_count = 7
        reserved, sleeping, wake_polls, offline, uninit1, notready_polls = False, False, 0, False, True, 0
        expected_go_online = 0
    elif mode == "door_open":
        page_decoding = page_printing = page_out = page_completed = startprint_count = 0
        reserved, sleeping, wake_polls, offline, uninit1, notready_polls = False, False, 0, True, True, 9999
        expected_go_online = None
    else:
        page_decoding, page_printing, page_out, page_completed, startprint_count = 5, 1, 0, 0, 3
        reserved, sleeping, wake_polls, offline, uninit1, notready_polls = False, True, 0, True, True, 2
        expected_go_online = 1

    max_buf_slots = 2 if mode == "tight_15slot_stream" else 15
    buf_slots = max_buf_slots
    cur_page_started_print = False
    go_online_count = 0
    streamed_startprint = False
    c0a0_packets = 0
    d0a0_records = []
    job_id = 5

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
            send_reply(0xA1A1, bytes([0x00, 0x0B, 0xBD, 0x09, 0x01, 0x01, 0xF0, 0xFF, 0x40, 0x00, 0x00, 0x00]))
        elif cmd == 0xA0A8:
            if wake_polls > 0:
                wake_polls -= 1
                if wake_polls == 0:
                    sleeping = False
            if cur_page_started_print and buf_slots < max_buf_slots:
                buf_slots = max_buf_slots
            is_notready = sleeping or (notready_polls > 0)
            if not sleeping and notready_polls > 0:
                notready_polls -= 1
            xstat = bytearray(88)
            xstat[0] = (
                (0x00 if reserved else 0x01)
                | (0x02 if is_notready else 0x00)
                | (0x10 if offline else 0x00)
                | (0x20 if uninit1 else 0x00)
            )
            xstat[1] = 0xBC if reserved else 0xBF
            xstat[4] = buf_slots
            xstat[10] = 0x80
            eng_val = 0x4000 if mode == "door_open" else (0x8000 if sleeping else 0x0000)
            struct.pack_into("<H", xstat, 12, eng_val)
            struct.pack_into("<HHHH", xstat, 14, page_decoding, page_printing, page_out, page_completed)
            struct.pack_into("<H", xstat, 28, job_id)
            struct.pack_into("<H", xstat, 34, startprint_count)
            send_reply(0xA0A8, bytes(xstat))
        elif cmd == 0xA0A1:
            send_reply(0xA0A1, bytes([0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00]))
        elif cmd == 0xA2A0:
            reserved = True
            send_reply(0xA2A0, struct.pack("<HH", 0x0000, job_id))
        elif cmd == 0xE0BA:
            assert reserved, "SetPowerDown (0xE0BA) sent BEFORE ReserveUnit (0xA2A0)!"
            assert body == b"\x01\x00"
            if sleeping:
                wake_polls = 2
                notready_polls = 1
            send_reply(cmd, b"\x00\x00")
        elif cmd == 0xE0A4:
            if mode != "door_open":
                notready_polls = 2
            buf_slots = max_buf_slots
            send_reply(cmd, b"\x00\x00")
        elif cmd in (0xE1A2, 0xE1A1, 0xE0A2, 0xE0A3, 0xE1AA, 0xE1B6):
            send_reply(cmd, b"\x00\x00")
        elif cmd == 0xE0A9:
            reserved = False
            send_reply(cmd, b"\x00\x00")
        elif cmd == 0xE0A6:
            offline = True
            send_reply(cmd, b"\x00\x00")
        elif cmd == 0xE0A5:
            assert reserved and not sleeping and notready_polls == 0 and len(body) == 16
            (start_pg,) = struct.unpack_from("<H", body, 4)
            offline = False
            uninit1 = True  # Real CAPT 3.0 keeps bit 0x20 set while online (Bas=0xBC20)
            go_online_count += 1
            page_decoding = page_printing = page_out = page_completed = startprint_count = start_pg
            send_reply(cmd, b"\x00\x00")
        elif cmd == 0xD0A9:
            assert reserved and not sleeping and not offline and notready_polls == 0
            pos = 0
            while pos < len(body):
                scmd, splen = struct.unpack_from("<HH", body, pos)
                sbody = body[pos + 4 : pos + splen]
                if scmd == 0xD0A0:
                    d0a0_records.append(sbody)
                elif scmd == 0xD0A2:
                    page_decoding += 1
                    cur_page_started_print = False
                pos += splen
        elif cmd == 0xC0A0:
            assert reserved and not sleeping and not offline
            assert buf_slots > 0, "DEADLOCK: 0xC0A0 sent when BufLevel == 0!"
            assert len(body) <= 0xFF00
            buf_slots -= 1
            c0a0_packets += 1
        elif cmd == 0xC0A4:
            if not cur_page_started_print:
                pass
            else:
                streamed_startprint = True
        elif cmd == 0xE0A7:
            (sp_page,) = struct.unpack("<H", body)
            assert sp_page == page_decoding
            cur_page_started_print = True
            buf_slots = max_buf_slots
            page_printing = page_out = page_completed = startprint_count = sp_page
            send_reply(0xE0A7, b"\x00\x00")
        else:
            raise AssertionError(f"Unhandled opcode 0x{cmd:04X}")

    rc = proc.wait(timeout=15)
    log_f.seek(0)
    stderr_bytes = log_f.read()
    log_f.close()
    os.close(prn_out_r)
    os.close(prn_bc_w)
    sc_parent.close()

    if mode == "door_open":
        assert rc == 1 and len(d0a0_records) == 0 and c0a0_packets == 0 and not reserved
        print("[PASS] door_open: refused GoOnline cleanly, 0 video packets sent, unit released")
        return

    assert rc == 0, f"rastertocapt exited {rc}:\n{stderr_bytes.decode(errors='replace')}"
    assert not reserved
    assert go_online_count == expected_go_online
    assert len(d0a0_records) == 2

    for d0 in d0a0_records:
        assert len(d0) == 68
        model_id = struct.unpack_from("<H", d0, 2)[0]
        margin_h, margin_w, line_size, img_height, paper_w, paper_h = struct.unpack_from("<HHHHHH", d0, 22)
        assert model_id == 0x09BD
        assert d0[13] == 0x11 and d0[16] == 2 and d0[18] == 0 and d0[54] == 0x40
        assert (margin_h, margin_w, line_size, img_height, paper_w, paper_h) == (118, 118, 1184, 6778, 4960, 7014)

    if mode == "tight_15slot_stream":
        assert streamed_startprint, "Expected mid-page StartPrint when BufLevel slots hit 0"
    print(f"[PASS] {mode}: 2 A4 pages (2 bpp, LineSize=1184), {c0a0_packets} C0A0 block(s), GoOnline={go_online_count}")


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
    print("All CAPT 3.0 LBP6020 protocol tests PASSED.")


if __name__ == "__main__":
    main()
