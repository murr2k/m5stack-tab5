"""DIG-734 tail check for disp_pipe's PPA transfers (esp-idf#19462).

Mirrors the bypass decision in v6.1.1 components/esp_driver_ppa/src/ppa_srm.c
for ESP32-P4 rev < 3 (macro block fixed at 16x16), RGB565 out, scale 1.
A transfer is "stock-unsafe" when it is cut into more than one unit and its
tail is exactly the 2D-DMA FIFO depth (1536 bits): stock uses '<' and does not
bypass it; '<=' (the fix proposed in #19462) and our always-bypass both do.
"""
FIFO_BITS = 12 * 128
BPP = 16          # RGB565
W_DIV = 64        # not ARGB8888/RGB888
H_MB = 16         # rev < 3


def tail(in_w, in_h, angle):
    # in_w/in_h: the PPA input block (pixels, as passed in ppa_srm_oper_config_t)
    if angle in (90, 270):
        bw, bh = in_h, in_w
    else:
        bw, bh = in_w, in_h
    w_left = bw % W_DIV or W_DIV
    h_left = bh % H_MB or H_MB
    multi = bw > W_DIV or bh > H_MB
    return multi, w_left * h_left * BPP


def stock_unsafe(in_w, in_h, angle):
    multi, bits = tail(in_w, in_h, angle)
    return multi and bits == FIFO_BITS


# 1) LVGL strips, rotated 90: the input block is the LVGL area slice,
#    width w (1..1280 UI px) x height h (1..24 rows).
strips = [(w, h) for w in range(1, 1281) for h in range(1, 25)]
bad_strips = [(w, h) for (w, h) in strips if stock_unsafe(w, h, 90)]
print(f"rotated strips: {len(bad_strips)} of {len(strips)} geometries stock-unsafe "
      f"({100 * len(bad_strips) / len(strips):.2f}%)")
by_h = {}
for w, h in bad_strips:
    by_h.setdefault(h, set()).add(w % 16)
for h in sorted(by_h):
    print(f"  h={h:2d} rows: width % 16 in {sorted(by_h[h])}")

# 2) Repair copies, angle 0, panel coordinates (720 x 1280), any rect.
rects = [(w, h) for w in range(1, 721) for h in range(1, 1281, 1)]
bad_rects = sum(1 for (w, h) in rects if stock_unsafe(w, h, 0))
print(f"repair copies: {bad_rects} of {len(rects)} rect sizes stock-unsafe "
      f"({100 * bad_rects / len(rects):.2f}%)")

# 3) Known disp_pipe cases.
for name, (w, h, a) in {
    "full-width strip 1280x24": (1280, 24, 90),
    "bench small patch strips 160x24": (160, 24, 90),
    "bench small patch last strip 160x12": (160, 12, 90),
    "full-screen repair 720x1280": (720, 1280, 0),
}.items():
    multi, bits = tail(w, h, a)
    print(f"  {name}: tail {bits} bits, multi-unit {multi}, stock-unsafe {stock_unsafe(w, h, a)}")
