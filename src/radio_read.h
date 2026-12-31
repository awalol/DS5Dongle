#pragma once

// Polling build, core 0. Schedule a fresh HCI poll after a failed bus read.
void radio_retry_task();
