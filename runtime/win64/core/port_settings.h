/* The port's settings (port_settings.c). They are fixed: nothing reads them from a file. */
#pragma once

/* Hands the settings to the runtime, the Vulkan driver and vkd3d-proton. Called before any of them
 * starts (StartActivity, and again from SDL_main in case Android restarted the game on its own). */
void port_settings_apply(void);
/* One log line per setting. */
void port_settings_log(void (*line)(const char *fmt, ...));
