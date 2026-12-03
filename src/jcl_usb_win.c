/* USB serial ports on Windows (SetupAPI + configuration manager). */
#include "jcl_flash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devguid.h>

/* VID, PID (0 = any), kind, description */
static const struct {
    uint16_t    vid, pid;
    uint8_t     kind;
    const char *desc;
} k_known[] = {
    {0x303A, 0x1001, JCL_USB_ESP_NATIVE, "USB JTAG/serial"},
    {0x303A, 0,      JCL_USB_BRIDGE,     "Espressif USB"  },
    {0x10C4, 0xEA60, JCL_USB_BRIDGE,     "CP210x"         },
    {0x1A86, 0x7523, JCL_USB_BRIDGE,     "CH340"          },
    {0x1A86, 0x55D4, JCL_USB_BRIDGE,     "CH9102"         },
    {0x1A86, 0x55D3, JCL_USB_BRIDGE,     "CH343"          },
    {0x0403, 0x6001, JCL_USB_BRIDGE,     "FTDI"           },
    {0x0403, 0x6010, JCL_USB_BRIDGE,     "FTDI"           },
    {0x0403, 0x6014, JCL_USB_BRIDGE,     "FTDI"           },
    {0x0403, 0x6015, JCL_USB_BRIDGE,     "FTDI"           },
};

static unsigned hex_after(const char *s, const char *key) {
    const char *p = strstr(s, key);
    return p ? (unsigned)strtoul(p + strlen(key), NULL, 16) : 0;
}

/* "A0:85:E3:F0:44:10" -> 6 bytes */
static bool parse_mac(const char *s, uint8_t mac[6]) {
    unsigned v[6];
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)v[i];
    return true;
}

static int port_num(const char *p) { return strncmp(p, "COM", 3) == 0 ? atoi(p + 3) : 0; }

static int cmp_port(const void *a, const void *b) {
    return port_num(((const jcl_usb_port_t *)a)->port) - port_num(((const jcl_usb_port_t *)b)->port);
}

int jcl_usb_list(jcl_usb_port_t *out, int max) {
    HDEVINFO set = SetupDiGetClassDevsA(&GUID_DEVCLASS_PORTS, NULL, NULL, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return 0;
    int             n = 0;
    SP_DEVINFO_DATA d = {.cbSize = sizeof(d)};
    for (DWORD i = 0; n < max && SetupDiEnumDeviceInfo(set, i, &d); i++) {
        char id[MAX_DEVICE_ID_LEN];
        if (CM_Get_Device_IDA(d.DevInst, id, sizeof(id), 0) != CR_SUCCESS || strncmp(id, "USB\\", 4) != 0) continue;
        unsigned vid = hex_after(id, "VID_"), pid = hex_after(id, "PID_");
        int      k = -1;
        for (int j = 0; j < (int)(sizeof(k_known) / sizeof(k_known[0])); j++) {
            if (k_known[j].vid == vid && (!k_known[j].pid || k_known[j].pid == pid)) {
                k = j;
                break;
            }
        }
        if (k < 0) continue;

        HKEY key = SetupDiOpenDevRegKey(set, &d, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (key == INVALID_HANDLE_VALUE) continue;
        char  name[32] = "";
        DWORD len = sizeof(name) - 1, type = 0;
        LONG  rc = RegQueryValueExA(key, "PortName", NULL, &type, (BYTE *)name, &len);
        RegCloseKey(key);
        if (rc != ERROR_SUCCESS || strncmp(name, "COM", 3) != 0) continue;

        jcl_usb_port_t *p = &out[n++];
        memset(p, 0, sizeof(*p));
        snprintf(p->port, sizeof(p->port), "%s", name);
        snprintf(p->desc, sizeof(p->desc), "%s", k_known[k].desc);
        p->vid  = (uint16_t)vid;
        p->pid  = (uint16_t)pid;
        p->kind = k_known[k].kind;
        if (p->kind == JCL_USB_ESP_NATIVE) {
            /* the serial port is interface 0 of a composite device whose serial number is the MAC */
            DEVINST parent;
            char    pid_str[MAX_DEVICE_ID_LEN];
            if (CM_Get_Parent(&parent, d.DevInst, 0) == CR_SUCCESS &&
                CM_Get_Device_IDA(parent, pid_str, sizeof(pid_str), 0) == CR_SUCCESS) {
                const char *sn = strrchr(pid_str, '\\');
                p->has_mac     = sn && parse_mac(sn + 1, p->mac);
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    qsort(out, n, sizeof(*out), cmp_port);
    return n;
}
