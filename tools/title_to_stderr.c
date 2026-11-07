/* LD_PRELOAD shim: ps2-web-recomp's windowed runner reports fps, CPU and idle
 * shares only in its window title. This prints every title to stderr instead,
 * so a windowed (threaded) run can be measured without reading the screen.
 * build: cc -shared -fPIC -o title_to_stderr.so tools/title_to_stderr.c */
#include <stdio.h>
void SDL_SetWindowTitle(void *window, const char *title) {
    (void)window;
    fprintf(stderr, "[title] %s\n", title);
}
