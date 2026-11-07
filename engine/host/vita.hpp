#pragma once

// PS Vita startup and status (host/vita.cpp).

// Opens the log, reads the options file and replaces argc/argv with the runner's
// arguments, all under ux0:data/gt4vita/.
void vita_setup(int &argc, char **&argv);

// Free user main memory in MB, for the status line in the log.
double vita_free_mb();

// Resets the idle timers, so a long unattended run does not dim the screen or suspend.
void vita_keep_awake();
