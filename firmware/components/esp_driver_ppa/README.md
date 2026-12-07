# esp_driver_ppa (project override)

Copy of `components/esp_driver_ppa` from ESP-IDF v6.1.1
(commit 051e4c4eb20346e043cdd47bc388fde75ff8af63), Apache-2.0, without its
`test_apps`. A component here takes precedence over the ESP-IDF one of the
same name, so the IDF install stays untouched.

Project change, in `src/ppa_srm.c` plus `Kconfig`: the rule that decides per
SRM transaction whether to bypass the macro-block order (the DIG-734
hardware workaround) is selectable:

- `PPA_OVERRIDE_DIG734_ALWAYS` (default): bypass every transaction. This is
  Espressif's "Temporary fix for the PPA hang issue" (patch shipped with
  `espressif/esp_lvgl_adapter`) and what v0.1.0 runs.
- `PPA_OVERRIDE_DIG734_LE`: v6.1.1's rule with `<=` instead of `<`. A tail of
  exactly the 2D-DMA FIFO depth (12 x 128 = 1536 bits) is not bypassed by
  the released code and can stall for good (esp-idf#19462).
- `PPA_OVERRIDE_DIG734_STOCK`: v6.1.1 as released, for reproducing that.

The race fixes v0.1.0's override carried (9da8ff53, 2f520399, fa77eacf) are
in v6.1.1 already.

Remove this directory when an IDF release has the #19462 fix and a soak test
with `main/disp_pipe.c` passes on it.
