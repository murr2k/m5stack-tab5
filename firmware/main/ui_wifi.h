// Full-screen Wi-Fi picker: scan list, password entry with an on-screen
// keyboard, connect with automatic fallback, forget saved networks.
#pragma once

// Opens the picker over the status screen. Call from the LVGL task (an event
// callback or timer). Does nothing if it is already open.
void ui_wifi_picker_open(void);
