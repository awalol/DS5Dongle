#pragma once

// Low-power idle for the Wake-on-LAN build: that dongle stays powered for hours with
// the PC off, and its load can make the coils of a hub or charger supply whine.
// Call once per main-loop iteration.
void idle_power_task(void);
