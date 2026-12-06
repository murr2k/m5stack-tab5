# esp_driver_ppa (project override)

Copy of `components/esp_driver_ppa` from ESP-IDF v5.5.3
(commit 2c211b236707889e8400c4dc5644dd5c4ee071e0), Apache-2.0. A component
here takes precedence over the ESP-IDF one of the same name, so the shared
IDF install stays untouched.

Project change, in `src/ppa_srm.c`: the DIG-734 hardware workaround that decides
per transaction whether to bypass the SRM macro-block order is replaced by an
unconditional bypass. This is Espressif's "Temporary fix for the PPA hang
issue" (patch `0001-bugfix-ppa-Temporary-fix-for-the-PPA-hang-issue.patch`
shipped with `espressif/esp_lvgl_adapter`, written for IDF v6.0), for a PPA
hang that freezes the display when frames are rotated 90/270 degrees in
stripes into DPI frame buffers, as `main/disp_pipe.c` does.

Also applied, unchanged, from ESP-IDF `release/v5.5` (after the v5.5.6 tag):

- 9da8ff53 `fix(ppa): decide engine idleness under the engine spinlock`. It
  fixes stranded transactions when the submitter runs on the other core from
  the PPA interrupt. It also clears a stale per-transaction semaphore give
  left by an earlier non-blocking use, which made a later blocking call
  return before its transaction had finished.
- 2f520399 `fix(ppa): make trans_elm recycle process safer`
- fa77eacf `fix(ppa): fix some minor races in ppa_core.c`

`main/disp_pipe.c` submits only non-blocking transactions and waits on its
own completion flag, so it does not depend on these fixes. They are kept as
defence.

Remove this directory when moving to an IDF release that contains all four
changes: check that `ppa_srm.c` handles 90/270-degree rotation in the DIG-734
workaround (upstream e106b16b), or always bypasses the macro-block order, and
that `ppa_core.c` has the `busy` flag from 9da8ff53.
