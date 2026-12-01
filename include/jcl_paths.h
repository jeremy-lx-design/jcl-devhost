/* Per-user config directory: %APPDATA%\<app>, ~/Library/Application Support/<app>, $XDG_CONFIG_HOME/<app>. */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Application name: config folder, and the default MQTT topic prefix. Call before anything else. */
void        jcl_paths_set_app(const char *name);
const char *jcl_paths_app(void);

void        jcl_config_dir(char *out, size_t cap);
/* Path of a file in the config directory (created if needed). */
void        jcl_config_path(const char *file, char *out, int cap);

#ifdef __cplusplus
}
#endif
