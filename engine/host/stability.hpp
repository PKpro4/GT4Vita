#pragma once

// Vita stability helpers (stability.cpp). stability_options() runs after options.txt has set the
// environment (PS2_SAFE=1, unknown-key warnings); stability_start() installs the crash report and
// starts the log-flush / watchdog thread.
void stability_options(void);
void stability_start(const char *dir);
