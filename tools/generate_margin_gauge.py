#!/usr/bin/env python3
"""Generate an A4 1:1 margin, fold-symmetry, and bank-card scale gauge PDF.

Usage (with uv or pip pymupdf):
    uv run --with pymupdf python tools/generate_margin_gauge.py margin_check_a4.pdf
    lp -d LBP6020 -o media=A4 margin_check_a4.pdf
"""

import sys
import pymupdf

MM = 72.0 / 25.4
W_MM, H_MM = 210.0, 297.0


def generate(out_path: str) -> None:
    doc = pymupdf.open()
    page = doc.new_page(width=W_MM * MM, height=H_MM * MM)
    shape = page.new_shape()

    def pt(x_mm: float, y_mm: float):
        return pymupdf.Point(x_mm * MM, y_mm * MM)

    def rect_mm(x0: float, y0: float, x1: float, y1: float):
        return pymupdf.Rect(x0 * MM, y0 * MM, x1 * MM, y1 * MM)

    # 5.2 mm dashed frame (just inside LBP6020 5.0 mm hardware printable boundary)
    shape.draw_rect(rect_mm(5.2, 5.2, W_MM - 5.2, H_MM - 5.2))
    shape.finish(color=(0, 0, 0), width=0.9, dashes="[4 3] 0")
    # 10.0 mm bold frame (fold-in-half hold-to-light symmetry frame)
    shape.draw_rect(rect_mm(10.0, 10.0, W_MM - 10.0, H_MM - 10.0))
    shape.finish(color=(0, 0, 0), width=1.4)
    # 20.0 mm standard margin frame
    shape.draw_rect(rect_mm(20.0, 20.0, W_MM - 20.0, H_MM - 20.0))
    shape.finish(color=(0, 0, 0), width=0.6)

    # Center crosshair at (105.0, 148.5 mm)
    cx, cy = W_MM / 2.0, H_MM / 2.0
    shape.draw_line(pt(cx - 12, cy), pt(cx + 12, cy))
    shape.draw_line(pt(cx, cy - 12), pt(cx, cy + 12))
    shape.finish(color=(0, 0, 0), width=1.1)
    shape.draw_circle(pt(cx, cy), 4.0 * MM)
    shape.draw_circle(pt(cx, cy), 8.0 * MM)
    shape.finish(color=(0, 0, 0), width=0.7)

    # ISO/IEC 7810 ID-1 bank card 1:1 box (85.60 x 53.98 mm)
    cw, ch = 85.60, 53.98
    cx0, cy0 = cx - cw / 2.0, 174.0
    shape.draw_rect(rect_mm(cx0, cy0, cx0 + cw, cy0 + ch))
    shape.finish(color=(0, 0, 0), width=1.3)

    # 0..160 mm horizontal ruler at y = 246 mm
    ry, rx0 = 246.0, 25.0
    shape.draw_line(pt(rx0, ry), pt(rx0 + 160.0, ry))
    shape.finish(color=(0, 0, 0), width=0.9)
    for m in range(161):
        tlen = 5.5 if m % 10 == 0 else (3.5 if m % 5 == 0 else 1.8)
        shape.draw_line(pt(rx0 + m, ry), pt(rx0 + m, ry - tlen))
        shape.finish(color=(0, 0, 0), width=0.8 if m % 10 == 0 else 0.45)

    shape.commit()
    page.insert_text(pt(25, 40), "Canon LBP6020 A4 1:1 Margin & Scale Gauge (210 x 297 mm)", fontsize=12)
    page.insert_text(pt(25, 52), "1. Dashed outer border = 5.2 mm (5.0 mm HW printable limit on all 4 edges).", fontsize=9)
    page.insert_text(pt(25, 62), "2. Bold border = 10.0 mm: fold sheet in half to verify left/right & top/bottom symmetry.", fontsize=9)
    page.insert_text(pt(25, 72), "3. Thin border = 20.0 mm; center target (+) = (105.0, 148.5 mm).", fontsize=9)
    page.insert_text(pt(cx0 + 6, cy0 + 24), "ISO ID-1 Card 1:1 Reference: 85.60 x 53.98 mm", fontsize=9.5)
    page.insert_text(pt(cx0 + 6, cy0 + 35), "Place any bank/plastic card here to verify 100% 1:1 scale.", fontsize=8)
    page.insert_text(pt(rx0, ry + 10), "0..160 mm ruler (1:1)", fontsize=8.5)

    doc.save(out_path)
    print(f"Saved {out_path}")


if __name__ == "__main__":
    generate(sys.argv[1] if len(sys.argv) > 1 else "margin_check_a4.pdf")
