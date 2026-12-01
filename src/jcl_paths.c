#include "jcl_paths.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define MKDIR(p) mkdir((p), 0700)
#endif

static const char *s_app = "jcl";

void               jcl_paths_set_app(const char *name) { s_app = name; }

const char        *jcl_paths_app(void) { return s_app; }

void               jcl_config_dir(char *out, size_t cap) {
#ifdef _WIN32
    const char *base = getenv("APPDATA");
    snprintf(out, cap, "%s\\%s", base ? base : ".", s_app);
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    snprintf(out, cap, "%s/Library/Application Support/%s", home ? home : ".", s_app);
#else
    const char *xdg  = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0]) {
        snprintf(out, cap, "%s/%s", xdg, s_app);
    } else {
        snprintf(out, cap, "%s/.config/%s", home ? home : ".", s_app);
    }
#endif
}

void jcl_config_path(const char *file, char *out, int cap) {
    char dir[480];
    jcl_config_dir(dir, sizeof(dir));
    MKDIR(dir); /* ok if it exists */
#ifdef _WIN32
    snprintf(out, cap, "%s\\%s", dir, file);
#else
    snprintf(out, cap, "%s/%s", dir, file);
#endif
}
