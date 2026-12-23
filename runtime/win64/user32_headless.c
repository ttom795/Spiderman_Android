/* Headless backend for the window layer: host test builds without SDL.
 * No real windows and no events; the game's main window exists only as a
 * runtime handle, and XInput reports just the virtual pad. */
#include "user32_be.h"
#if !U32_USE_SDL
#include <time.h>
#include <stddef.h>

void be_init(void) {}
void be_vulkan_ready(void) {}
int  be_poll(U32Event *e) { (void)e; return 0; }
void *be_window_create(int w, int h, const char *t) { (void)w; (void)h; (void)t; return NULL; }
void be_window_destroy(void *w) { (void)w; }
void be_window_show(void *w, int s) { (void)w; (void)s; }
void be_window_title(void *w, const char *t) { (void)w; (void)t; }
void be_message_box(const char *t, const char *m) { (void)t; (void)m; }
void be_set_client_size(int w, int h) { (void)w; (void)h; }
uint32_t be_ticks_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}
int  be_pad_present(int i) { (void)i; return 0; }
void be_pad_axes(int i, int ax[6]) { (void)i; for (int k = 0; k < 6; k++) ax[k] = 0; }
int  be_pad_key(int i, int kc) { (void)i; (void)kc; return -1; }
void be_pad_rumble(int i, uint16_t a, uint16_t b) { (void)i; (void)a; (void)b; }
#endif
