idf_component_register(SRCS "main.c" "wifi_sta.c" "lan_probe.c" "rtc_rx8130.c" "power.c"
                            "status.c" "ui.c" "ui_wifi.c" "tailnet.c" "wifi_store.c" "devname.c" "ui_common.c" "ui_devname.c" "imu.c" "maze.c" "game_maze.c" "energy.c" "ui_energy.c" "ui_tailnet.c" "sdcard.c" "powerlog.c" "fwupdate.c" "ui_firmware.c" "console.c" "perf.c" "touch.c" "disp_pipe.c" "bench.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "fonts/Montserrat-Medium.ttf")

# Lower bound for a plausible RTC time (set at configure time, so it only
# moves forward). An RTC reading older than this is treated as stale.
string(TIMESTAMP APP_BUILD_EPOCH "%s" UTC)
target_compile_definitions(${COMPONENT_LIB} PRIVATE APP_BUILD_EPOCH=${APP_BUILD_EPOCH}LL)
