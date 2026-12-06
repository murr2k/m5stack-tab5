// Guest-network isolation self-test: tries TCP connects to private-LAN hosts
// and expects every one to be blocked.
#pragma once

#include <stdbool.h>

// targets: comma-separated "a.b.c.d:port" list. Returns true if every target
// was blocked (isolation holds), false if any host answered (SYN-ACK or RST)
// or no valid target was given. blocked/total may be NULL.
bool lan_probe_run(const char *targets, int *blocked, int *total);
