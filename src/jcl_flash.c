/* Build scan and the flash job (esp-serial-flasher and its Windows port, on a worker thread). */
#include "jcl_flash.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>

#include "esp_loader.h"
#include "esp_loader_stubs.h"
#include "windows_port.h"

/* The library's Windows port, keeping its last warning / error for our messages. */
typedef struct {
    windows_port_t        w;
    esp_loader_port_ops_t ops;
    char                  last_log[160];
} port_t;

static void port_log(esp_loader_port_t *port, esp_loader_log_level_t level, const char *fmt, va_list args) {
    port_t *p = container_of(port, port_t, w.port);
    if (level <= ESP_LOADER_LOG_LEVEL_WARN) vsnprintf(p->last_log, sizeof(p->last_log), fmt, args);
}

#define STUB_BLOCK 0x4000 /* esptool's block size with the flasher stub */
#define ROM_BLOCK  0x400
#define UART_FAST  921600 /* USB-UART bridges, once connected */

void jcl_mac_add(const uint8_t base[6], int n, uint8_t out[6]) {
    uint64_t v = 0;
    for (int i = 0; i < 6; i++) v = v << 8 | base[i];
    v += (uint64_t)n;
    for (int i = 5; i >= 0; i--, v >>= 8) out[i] = (uint8_t)v;
}

/* ------------------------------------------------------------------ */
/* Builds                                                              */

/* esp_image_header_t.chip_id -> name */
static const char *image_chip(uint16_t id) {
    switch (id) {
    case 0:  return "esp32";
    case 2:  return "esp32s2";
    case 5:  return "esp32c3";
    case 9:  return "esp32s3";
    case 12: return "esp32c2";
    case 13: return "esp32c6";
    case 16: return "esp32h2";
    case 18: return "esp32p4";
    case 20: return "esp32c61";
    case 23: return "esp32c5";
    default: return "";
    }
}

static uint32_t size_bytes(const char *s) {
    char *end;
    long  v = strtol(s, &end, 10);
    if (v <= 0) return 0;
    if (*end == 'M') return (uint32_t)v << 20;
    if (*end == 'K' || *end == 'k') return (uint32_t)v << 10;
    return 0;
}

/* App image: chip, version, project and jcl-ota board tag. */
static bool read_app(jcl_fw_build_t *b, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[0x140];
    size_t  n = fread(h, 1, sizeof(h), f);
    fclose(f);
    /* header (24) + first segment header (8) + esp_app_desc_t (magic 0xABCD5432) */
    if (n < sizeof(h) || h[0] != 0xE9 || h[32] != 0x32 || h[33] != 0x54 || h[34] != 0xCD || h[35] != 0xAB) {
        return false;
    }
    snprintf(b->chip, sizeof(b->chip), "%s", image_chip((uint16_t)(h[12] | h[13] << 8)));
    snprintf(b->version, sizeof(b->version), "%.32s", (const char *)h + 48);
    snprintf(b->project, sizeof(b->project), "%.32s", (const char *)h + 80);
    /* jcl-ota board tag right after the app descriptor: "BTLB" + name */
    if (memcmp(h + 0x120, "BTLB", 4) == 0) snprintf(b->board, sizeof(b->board), "%.27s", (const char *)h + 0x124);
    else snprintf(b->board, sizeof(b->board), "devkit");
    return true;
}

static bool load_build(const char *dir, jcl_fw_build_t *b) {
    char path[600];
    snprintf(path, sizeof(path), "%s/flash_args", dir);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    memset(b, 0, sizeof(*b));
    snprintf(b->dir, sizeof(b->dir), "%s", dir);
    b->app = -1;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        const char *fs              = strstr(line, "--flash_size ");
        if (fs) b->flash_bytes = size_bytes(fs + 13);
        unsigned long off;
        char          rel[512];
        if (strncmp(line, "0x", 2) != 0 || sscanf(line, "%lx %511s", &off, rel) != 2) continue;
        if (b->n_parts == JCL_FW_MAX_PARTS) break;
        b->parts[b->n_parts].offset = (uint32_t)off;
        snprintf(b->parts[b->n_parts].path, sizeof(b->parts[0].path), "%s/%s", dir, rel);
        if (b->app < 0 && off && read_app(b, b->parts[b->n_parts].path)) b->app = b->n_parts;
        b->n_parts++;
    }
    fclose(f);
    return b->app >= 0 && b->chip[0];
}

int jcl_fw_scan(const char *dir, jcl_fw_build_t *out, int max) {
    int n = 0;
    if (n < max && load_build(dir, &out[n])) n++;
    char pattern[600];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE           h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return n;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
        char sub[600];
        snprintf(sub, sizeof(sub), "%s/%s", dir, fd.cFileName);
        if (n < max && load_build(sub, &out[n])) n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

/* ------------------------------------------------------------------ */
/* Job                                                                 */

static const char *const k_chips[] = {"esp8266", "esp32",   "esp32s2", "esp32c3",  "esp32s3",  "esp32c2",  "esp32c5",
                                      "esp32h2", "esp32c6", "esp32p4", "esp32c61", "esp32s31", "esp32h21", "esp32h4"};

struct jcl_flash {
    CRITICAL_SECTION   lock;
    HANDLE             thread;
    jcl_flash_status_t st;
    /* job */
    bool               write;
    bool               erase_all;
    jcl_fw_build_t     build;
    char               port[32];
};

static void set_step(jcl_flash_t *f, const char *step, int pct) {
    EnterCriticalSection(&f->lock);
    snprintf(f->st.step, sizeof(f->st.step), "%s", step);
    if (pct >= 0) f->st.pct = pct;
    LeaveCriticalSection(&f->lock);
}

static void fail(jcl_flash_t *f, const port_t *p, const char *fmt, ...) {
    EnterCriticalSection(&f->lock);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(f->st.error, sizeof(f->st.error), fmt, ap);
    va_end(ap);
    if (p && p->last_log[0] && n > 0 && n < (int)sizeof(f->st.error)) {
        snprintf(f->st.error + n, sizeof(f->st.error) - n, " (%s)", p->last_log);
    }
    f->st.state = JCL_FLASH_FAILED;
    LeaveCriticalSection(&f->lock);
}

/* Only the stubs for chips we may meet: the bundled set would add every chip's. */
static const esp_stub_t *stub_for(esp_loader_t *loader, target_chip_t chip, void *ctx) {
    (void)loader;
    (void)ctx;
    switch (chip) {
    case ESP32S3_CHIP: return &esp_stub_esp32s3;
    case ESP32C6_CHIP: return &esp_stub_esp32c6;
    case ESP32C3_CHIP: return &esp_stub_esp32c3;
    case ESP32_CHIP:   return &esp_stub_esp32;
    default:           return NULL;
    }
}

static uint8_t *read_file(const char *path, uint32_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t padded = ((uint32_t)n + 3) & ~3u;
    uint8_t *buf    = n > 0 ? malloc(padded) : NULL;
    if (buf) {
        memset(buf + n, 0xFF, padded - (uint32_t)n);
        if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    *size = padded;
    return buf;
}

static bool write_parts(jcl_flash_t *f, esp_loader_t *l, port_t *p) {
    uint64_t total = 0, done = 0;
    uint8_t *data[JCL_FW_MAX_PARTS] = {0};
    uint32_t size[JCL_FW_MAX_PARTS] = {0};
    bool     ok                     = true;
    for (int i = 0; ok && i < f->build.n_parts; i++) {
        data[i] = read_file(f->build.parts[i].path, &size[i]);
        if (!data[i]) {
            fail(f, NULL, "can't read %s", f->build.parts[i].path);
            ok = false;
        }
        total += size[i];
    }
    uint32_t block = l->_stub_running ? STUB_BLOCK : ROM_BLOCK;
    for (int i = 0; ok && i < f->build.n_parts; i++) {
        const char *name = strrchr(f->build.parts[i].path, '/');
        char        step[64];
        snprintf(step, sizeof(step), "Writing %s", name ? name + 1 : f->build.parts[i].path);
        set_step(f, step, -1);
        esp_loader_flash_cfg_t cfg = {.offset = f->build.parts[i].offset, .image_size = size[i], .block_size = block};
        esp_loader_error_t     e   = esp_loader_flash_start(l, &cfg);
        for (uint32_t o = 0; e == ESP_LOADER_SUCCESS && o < size[i]; o += block) {
            uint32_t n = size[i] - o < block ? size[i] - o : block;
            e          = esp_loader_flash_write(l, &cfg, data[i] + o, n);
            done += n;
            set_step(f, step, (int)(done * 100 / total));
        }
        if (e == ESP_LOADER_SUCCESS) e = esp_loader_flash_finish(l, &cfg);
        if (e != ESP_LOADER_SUCCESS) {
            fail(f, p, e == ESP_LOADER_ERROR_INVALID_MD5 ? "%s: verify failed" : "%s: write failed (%d)", step + 8,
                 (int)e);
            ok = false;
        }
    }
    for (int i = 0; i < JCL_FW_MAX_PARTS; i++) free(data[i]);
    return ok;
}

static DWORD WINAPI job(void *arg) {
    jcl_flash_t   *f = arg;
    jcl_usb_port_t ports[16];
    int            n        = jcl_usb_list(ports, 16);
    bool           usb_jtag = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(ports[i].port, f->port) == 0) usb_jtag = ports[i].kind == JCL_USB_ESP_NATIVE;
    }
    port_t p      = {0};
    p.ops         = windows_uart_ops;
    p.ops.log     = port_log;
    p.ops.log_hex = NULL;
    p.w.port.ops  = &p.ops;
    p.w.device    = f->port;
    p.w.baudrate  = 115200;
    esp_loader_t l;
    set_step(f, "Opening port", 0);
    if (esp_loader_init_serial(&l, &p.w.port) != ESP_LOADER_SUCCESS) {
        fail(f, NULL, "can't open %s (in use by another program?)", f->port);
        return 0;
    }
    set_step(f, "Connecting to the bootloader", -1);
    esp_loader_connect_args_t ca = ESP_LOADER_CONNECT_DEFAULT();
    esp_loader_error_t        e =
        f->write ? esp_loader_connect_with_stub_provider(&l, &ca, stub_for, NULL) : esp_loader_connect(&l, &ca);
    if (e == ESP_LOADER_ERROR_UNSUPPORTED_CHIP && f->write) e = esp_loader_connect(&l, &ca); /* ROM only */
    if (e != ESP_LOADER_SUCCESS) {
        fail(f, &p, "no answer from the bootloader on %s (hold BOOT while plugging in, then retry)", f->port);
        esp_loader_deinit(&l);
        return 0;
    }
    target_chip_t chip = esp_loader_get_target(&l);
    uint8_t       mac[6];
    bool          has_mac = esp_loader_read_mac(&l, mac) == ESP_LOADER_SUCCESS;
    uint32_t      flash   = 0;
    esp_loader_flash_detect_size(&l, &flash);
    EnterCriticalSection(&f->lock);
    snprintf(f->st.chip, sizeof(f->st.chip), "%s", chip < ESP_MAX_CHIP ? k_chips[chip] : "unknown");
    f->st.has_mac = has_mac;
    if (has_mac) memcpy(f->st.mac, mac, 6);
    f->st.flash_bytes = flash;
    LeaveCriticalSection(&f->lock);

    bool ok = true;
    if (f->write) {
        if (strcmp(f->st.chip, f->build.chip) != 0) {
            fail(f, NULL, "this build is for %s, the board is %s", f->build.chip, f->st.chip);
            ok = false;
        } else if (flash && f->build.flash_bytes > flash) {
            fail(f, NULL, "this build needs %u MB of flash, the board has %u MB", f->build.flash_bytes >> 20,
                 flash >> 20);
            ok = false;
        }
        if (ok && !usb_jtag) esp_loader_change_transmission_rate(&l, UART_FAST);
        if (ok && f->erase_all) {
            set_step(f, "Erasing flash", -1);
            if (esp_loader_flash_erase(&l) != ESP_LOADER_SUCCESS) {
                fail(f, &p, "erase failed");
                ok = false;
            }
        }
        ok = ok && write_parts(f, &l, &p);
    }
    set_step(f, "Restarting the board", -1);
    esp_loader_reset_target(&l);
    esp_loader_deinit(&l);
    if (ok) {
        EnterCriticalSection(&f->lock);
        f->st.state = JCL_FLASH_DONE;
        f->st.pct   = 100;
        snprintf(f->st.step, sizeof(f->st.step), "%s", f->write ? "Flashed" : "Identified");
        LeaveCriticalSection(&f->lock);
    }
    return 0;
}

jcl_flash_t *jcl_flash_create(void) {
    jcl_flash_t *f = calloc(1, sizeof(*f));
    InitializeCriticalSection(&f->lock);
    return f;
}

static void join(jcl_flash_t *f) {
    if (f->thread) {
        WaitForSingleObject(f->thread, INFINITE);
        CloseHandle(f->thread);
        f->thread = NULL;
    }
}

void jcl_flash_destroy(jcl_flash_t *f) {
    if (!f) return;
    join(f);
    DeleteCriticalSection(&f->lock);
    free(f);
}

bool jcl_flash_busy(jcl_flash_t *f) {
    EnterCriticalSection(&f->lock);
    bool busy = f->st.state == JCL_FLASH_BUSY;
    LeaveCriticalSection(&f->lock);
    return busy;
}

static bool start(jcl_flash_t *f, const char *port, const jcl_fw_build_t *b, bool erase_all) {
    if (jcl_flash_busy(f)) return false;
    join(f);
    memset(&f->st, 0, sizeof(f->st));
    f->st.state = JCL_FLASH_BUSY;
    snprintf(f->st.port, sizeof(f->st.port), "%s", port);
    snprintf(f->port, sizeof(f->port), "%s", port);
    f->write     = b != NULL;
    f->erase_all = erase_all;
    if (b) f->build = *b;
    f->thread = CreateThread(NULL, 0, job, f, 0, NULL);
    if (!f->thread) {
        f->st.state = JCL_FLASH_FAILED;
        snprintf(f->st.error, sizeof(f->st.error), "can't start a thread");
        return false;
    }
    return true;
}

bool jcl_flash_probe(jcl_flash_t *f, const char *port) { return start(f, port, NULL, false); }

bool jcl_flash_write(jcl_flash_t *f, const char *port, const jcl_fw_build_t *b, bool erase_all) {
    return start(f, port, b, erase_all);
}

void jcl_flash_status(jcl_flash_t *f, jcl_flash_status_t *out) {
    EnterCriticalSection(&f->lock);
    *out = f->st;
    LeaveCriticalSection(&f->lock);
}

void jcl_flash_reset(jcl_flash_t *f) {
    if (jcl_flash_busy(f)) return;
    join(f);
    memset(&f->st, 0, sizeof(f->st));
}
