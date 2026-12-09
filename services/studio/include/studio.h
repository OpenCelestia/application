/*
 * studio.h - public interface of the Celestia Studio device service
 *
 * Loaded by app_main as a "so" module (settings.json modules entry):
 *   module_init(config_path) -> 0
 *   module_start()           -> 0  (spawns threads, non-blocking)
 *
 * Serves the PC sync tool on TCP 7777 (see docs/design/nova/anypi_nova_pc_studio.md).
 *
 * On the aos static image (KERNEL_AOS, e.g. anypi_mira_dev) the entries are
 * renamed studio_module_* so they cannot collide with ipc_cam's module_* in
 * the single user.elf link; the project's aos_dl.c dlopen shim dispatches
 * settings.json so_path libstudio.so to the studio_module_* pair.
 */
#ifndef STUDIO_H
#define STUDIO_H

#define STUDIO_VERSION "0.1.0"

#ifdef __cplusplus
extern "C"
{
#endif

#ifdef KERNEL_AOS
int studio_module_init(const char *config_path);
int studio_module_start(void);
void studio_module_exit(void);
#else
int module_init(const char *config_path);
int module_start(void);
void module_exit(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* STUDIO_H */
