/* Vulkan version check of the GPU driver (vkcheck.c). */
#ifndef PORT_VKCHECK_H
#define PORT_VKCHECK_H

/* 1 when the driver offers Vulkan 1.3 or later. driver_dir ends with '/'; both are "" for the system driver.
 * major / minor: the version found, 0.0 when the driver gave no GPU. Blocks while the driver loads. */
int vkc_check(const char *driver_dir, const char *driver_lib, int *major, int *minor);

#endif
