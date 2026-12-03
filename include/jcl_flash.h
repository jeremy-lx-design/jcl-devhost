/*
 * Boards on USB (Windows; jcl-devhost built with esp-serial-flasher, which
 * defines JCL_DEVHOST_FLASH): find ESP32 boards and flash ESP-IDF builds onto
 * them, no esptool or Python needed.
 *
 *   jcl_usb_list()    serial ports that can be ESP32 boards. Boards on the
 *                     chip's own USB port (S3, C3, C6...) report their MAC in
 *                     the USB serial number, so they're identified without
 *                     touching them.
 *   jcl_fw_scan()     flashable builds in a folder (ESP-IDF build dirs: their
 *                     flash_args, chip, board tag and version).
 *   jcl_flash_*()     one background job: probe a board (chip, MAC, flash
 *                     size) or write a build to it, with progress.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- USB ---- */

typedef enum {
    JCL_USB_ESP_NATIVE, /* the chip's own USB Serial/JTAG port (VID 303A) */
    JCL_USB_BRIDGE,     /* USB-UART bridge (CP210x, CH34x, FTDI): MAC unknown until probed */
} jcl_usb_kind_t;

typedef struct {
    char     port[32]; /* "COM10" */
    char     desc[64]; /* "USB JTAG/serial", "CP210x" */
    uint16_t vid, pid;
    uint8_t  kind;     /* jcl_usb_kind_t */
    bool     has_mac;
    uint8_t  mac[6];   /* base MAC; Bluetooth uses base + 2 */
} jcl_usb_port_t;

/* Ports that can be an ESP32 board, sorted by name. Returns how many (<= max). */
int  jcl_usb_list(jcl_usb_port_t *out, int max);

/* MAC + n (the Bluetooth address is base + 2 on every ESP32). */
void jcl_mac_add(const uint8_t base[6], int n, uint8_t out[6]);

/* ---- firmware builds ---- */

#define JCL_FW_MAX_PARTS 6

typedef struct {
    char     chip[16];  /* "esp32s3" */
    char     board[28]; /* jcl-ota board tag ("devkit" if none) */
    char     project[33];
    char     version[33];
    uint32_t flash_bytes; /* flash size the build expects */
    char     dir[512];    /* build dir */
    int      n_parts;
    struct {
        uint32_t offset;
        char     path[512];
    } parts[JCL_FW_MAX_PARTS];
    int app; /* index of the app image in parts */
} jcl_fw_build_t;

/* ESP-IDF builds in dir and its direct subfolders (anything with a flash_args). */
int jcl_fw_scan(const char *dir, jcl_fw_build_t *out, int max);

/* ---- flashing (one job at a time, on its own thread) ---- */

typedef enum {
    JCL_FLASH_IDLE,
    JCL_FLASH_BUSY,
    JCL_FLASH_DONE,
    JCL_FLASH_FAILED,
} jcl_flash_state_t;

typedef struct {
    jcl_flash_state_t state;
    int               pct; /* 0..100 while writing */
    char              step[64];
    char              error[160];
    /* known once connected to the bootloader */
    char              chip[16];
    bool              has_mac;
    uint8_t           mac[6];
    uint32_t          flash_bytes;
    char              port[32];
} jcl_flash_status_t;

typedef struct jcl_flash jcl_flash_t;

jcl_flash_t             *jcl_flash_create(void);
void                     jcl_flash_destroy(jcl_flash_t *f); /* waits for a running job */

/* Read chip, MAC and flash size from the bootloader, then restart the board. */
bool                     jcl_flash_probe(jcl_flash_t *f, const char *port);

/*
 * Write a build (bootloader, partition table, OTA data, app; each checked
 * with MD5), then restart the board. Refuses a build for another chip or a
 * bigger flash. erase_all: wipe the whole flash first (settings included).
 */
bool                     jcl_flash_write(jcl_flash_t *f, const char *port, const jcl_fw_build_t *b, bool erase_all);

void                     jcl_flash_status(jcl_flash_t *f, jcl_flash_status_t *out);
bool                     jcl_flash_busy(jcl_flash_t *f);
void                     jcl_flash_reset(jcl_flash_t *f); /* back to IDLE after DONE / FAILED */

#ifdef __cplusplus
}
#endif
