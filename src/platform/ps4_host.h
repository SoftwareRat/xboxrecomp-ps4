/*
 * ps4_host.h - PlayStation 4 (OpenOrbis / Orbis OS) host bootstrap and paths.
 *
 * Centralizes PS4 system module loading (Piglet GLES2, ShaccVSH runtime GLSL
 * compiler, Net, Pad, UserService, AudioOut), writable data directory setup
 * (/data/takedawn), and clean return to XMB.
 */
#ifndef XBOXRECOMP_PS4_HOST_H
#define XBOXRECOMP_PS4_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize PS4 system services, load Piglet + ShaccVSH modules, init net
 * and user service, and ensure /data/takedawn directories exist. Idempotent. */
int ps4_host_init(void);

/* Load Piglet (libScePigletv2VSH.sprx) and ShaccVSH (libSceShaccVSH.sprx)
 * if not already loaded. Returns 1 if Piglet is ready, 0 on failure. */
int ps4_host_load_piglet(void);

/* Returns 1 if Piglet GLES2 module is loaded. */
int ps4_host_piglet_ready(void);

/* Returns the loaded module handle for libScePigletv2VSH.sprx (or < 0). */
int32_t ps4_host_piglet_module(void);

/* Returns 1 if ShaccVSH runtime GLSL compiler module is loaded. */
int ps4_host_shacc_ready(void);

/* Read-only app bundle root ("/app0"). */
const char *ps4_host_app_dir(void);

/* Writable data / save / config / mod root ("/data/takedawn"). */
const char *ps4_host_data_dir(void);

/* Initial logged-in PS4 user ID (from sceUserServiceGetInitialUser). */
int32_t ps4_host_initial_user(void);

/* Search standard PS4 locations (/data/takedawn, /mnt/usb0, /mnt/usb1, /app0)
 * for a file (e.g. "Burnout 3 Takedown/default.xbe" or "default.xbe").
 * Writes full path into `out` and returns 1 if found, 0 otherwise. */
int ps4_host_find_file(const char *rel_path, char *out, unsigned out_size);

/* Write a crash-proof line directly to /data/takedawn/ps4_boot.log (raw fd). */
void ps4_log(const char *fmt, ...);

/* Exit cleanly back to the PS4 XMB home screen. */
void ps4_host_exit(int code);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_PS4_HOST_H */
