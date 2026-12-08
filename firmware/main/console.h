// Commands on the USB console (the USB-Serial-JTAG port idf.py flashes and
// monitors over): the tailnet auth key and file transfer to the SD card. The
// protocol is described in console.c; tools/tailnet_key.py and
// tools/sdcard.py drive it.
#pragma once

// Starts the low-priority task that reads console lines. Call once at boot,
// after nvs_flash_init().
void console_start(void);
