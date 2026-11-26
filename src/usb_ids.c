#include "usb_ids.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <windows.h>
#endif

#ifndef _WIN32
#  include <unistd.h>
#endif

/* ------------------------------------------------------------------------ */
/* built-in table (common devices; full data comes from an optional usb.ids) */
/* ------------------------------------------------------------------------ */

typedef struct uv_builtin_vendor {
    uint16_t vid;
    const char *name;
} uv_builtin_vendor;

typedef struct uv_builtin_product {
    uint16_t vid;
    uint16_t pid;
    const char *name;
} uv_builtin_product;

static const uv_builtin_vendor g_builtin_vendors[] = {
    { 0x0403, "Future Technology Devices International, Ltd" },
    { 0x0424, "Microchip Technology, Inc." },
    { 0x045e, "Microsoft Corp." },
    { 0x046d, "Logitech, Inc." },
    { 0x048d, "Integrated Technology Express, Inc." },
    { 0x04d9, "Holtek Semiconductor, Inc." },
    { 0x04e8, "Samsung Electronics Co., Ltd." },
    { 0x04f2, "Chicony Electronics Co., Ltd." },
    { 0x05ac, "Apple, Inc." },
    { 0x05e3, "Genesys Logic, Inc." },
    { 0x0781, "SanDisk Corp." },
    { 0x0951, "Kingston Technology" },
    { 0x0b05, "ASUSTek Computer, Inc." },
    { 0x0bda, "Realtek Semiconductor Corp." },
    { 0x0c45, "Microdia" },
    { 0x1058, "Western Digital Technologies, Inc." },
    { 0x13fe, "Phison Electronics Corp." },
    { 0x152d, "JMicron Technology Corp." },
    { 0x174c, "ASMedia Technology Inc." },
    { 0x18d1, "Google Inc." },
    { 0x1a40, "Terminus Technology Inc." },
    { 0x1b21, "ASMedia Technology Inc." },
    { 0x1d6b, "Linux Foundation" },
    { 0x2109, "VIA Labs, Inc." },
    { 0x2717, "Xiaomi Inc." },
    { 0x291a, "Anker" },
    { 0x2e04, "HMD Global" },
    { 0x413c, "Dell Computer Corp." },
    { 0x8086, "Intel Corp." },
};

static const uv_builtin_product g_builtin_products[] = {
    { 0x0403, 0x6001, "FT232 Serial (UART) IC" },
    { 0x0403, 0x6010, "FT2232C Dual USB-UART/FIFO IC" },
    { 0x0403, 0x6011, "FT4232H Quad HS USB-UART/FIFO IC" },
    { 0x0403, 0x6014, "FT232H Single HS USB-UART/FIFO IC" },
    { 0x0403, 0x6015, "FT231X USB UART" },
    { 0x045e, 0x00db, "Natural Ergonomic Keyboard 4000" },
    { 0x045e, 0x0745, "Nano Transceiver v1.0" },
    { 0x045e, 0x07b2, "2.4GHz Transceiver v8.0" },
    { 0x046d, 0x0825, "HD Webcam C270" },
    { 0x046d, 0x082d, "HD Pro Webcam C920" },
    { 0x046d, 0xc077, "M105/M185 Optical Mouse" },
    { 0x046d, 0xc31c, "Keyboard K120" },
    { 0x046d, 0xc52b, "Unifying Receiver" },
    { 0x046d, 0xc534, "Unifying Receiver" },
    { 0x048d, 0x5702, "RGB LED Controller" },
    { 0x04e8, 0x6860, "Galaxy" },
    { 0x04f2, 0xb6d9, "Integrated Camera" },
    { 0x05ac, 0x12a8, "iPhone" },
    { 0x05e3, 0x0608, "USB2.0 Hub" },
    { 0x05e3, 0x0610, "USB2.1 Hub" },
    { 0x05e3, 0x0620, "USB3.1 Hub" },
    { 0x0781, 0x5567, "Cruzer Blade" },
    { 0x0781, 0x5581, "Ultra" },
    { 0x0951, 0x1666, "DataTraveler 100 G3" },
    { 0x0bda, 0x0129, "RTS5129 Card Reader Controller" },
    { 0x0bda, 0x5411, "USB 3.0 Hub" },
    { 0x0bda, 0x8153, "RTL8153 Gigabit Ethernet Adapter" },
    { 0x0c45, 0x6366, "USB 2.0 Camera" },
    { 0x0c45, 0x8073, "USB DEVICE" },
    { 0x13fe, 0x4200, "USB Drive" },
    { 0x152d, 0x0578, "JMS567 SATA 6Gb/s bridge" },
    { 0x174c, 0x55aa, "ASM1051E SATA 6Gb/s bridge" },
    { 0x18d1, 0x4ee7, "Nexus/Pixel" },
    { 0x1a40, 0x0101, "USB 2.0 Hub" },
    { 0x1b21, 0x2142, "ASM2142 USB 3.1 Host Controller" },
    { 0x1d6b, 0x0002, "2.0 root hub" },
    { 0x1d6b, 0x0003, "3.0 root hub" },
    { 0x1d6b, 0x0104, "Multifunction Composite Gadget" },
    { 0x2109, 0x0813, "USB 3.0 Hub" },
    { 0x2109, 0x2813, "USB 3.0 Hub" },
    { 0x2717, 0xff40, "Xiaomi" },
    { 0x291a, 0x8337, "Anker USB-C Hub" },
};

/* ------------------------------------------------------------------------ */
/* optional usb.ids database                                                */
/* ------------------------------------------------------------------------ */

typedef struct uv_ext_vendor {
    uint16_t vid;
    char *name;
} uv_ext_vendor;

typedef struct uv_ext_product {
    uint16_t vid;
    uint16_t pid;
    char *name;
} uv_ext_product;

static uv_ext_vendor *g_vendors;
static int g_vendor_count;
static int g_vendor_cap;

static uv_ext_product *g_products;
static int g_product_count;
static int g_product_cap;

static char g_source[512] = "built-in table";
static bool g_initialized;

static char *uv_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *copy = (char *)malloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}

static void uv_trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

static void uv_clear_external(void) {
    for (int i = 0; i < g_vendor_count; i++) free(g_vendors[i].name);
    for (int i = 0; i < g_product_count; i++) free(g_products[i].name);
    free(g_vendors);
    free(g_products);
    g_vendors = NULL;
    g_products = NULL;
    g_vendor_count = g_vendor_cap = 0;
    g_product_count = g_product_cap = 0;
}

static bool uv_add_vendor(uint16_t vid, const char *name) {
    if (g_vendor_count == g_vendor_cap) {
        int cap = g_vendor_cap ? g_vendor_cap * 2 : 256;
        uv_ext_vendor *items = (uv_ext_vendor *)realloc(g_vendors, (size_t)cap * sizeof *items);
        if (!items) return false;
        g_vendors = items;
        g_vendor_cap = cap;
    }
    char *copy = uv_strdup(name);
    if (!copy) return false;
    g_vendors[g_vendor_count].vid = vid;
    g_vendors[g_vendor_count].name = copy;
    g_vendor_count++;
    return true;
}

static bool uv_add_product(uint16_t vid, uint16_t pid, const char *name) {
    if (g_product_count == g_product_cap) {
        int cap = g_product_cap ? g_product_cap * 2 : 4096;
        uv_ext_product *items = (uv_ext_product *)realloc(g_products, (size_t)cap * sizeof *items);
        if (!items) return false;
        g_products = items;
        g_product_cap = cap;
    }
    char *copy = uv_strdup(name);
    if (!copy) return false;
    g_products[g_product_count].vid = vid;
    g_products[g_product_count].pid = pid;
    g_products[g_product_count].name = copy;
    g_product_count++;
    return true;
}

static bool uv_parse_ids(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;

    char line[1024];
    uint16_t current_vid = 0;
    int before = g_product_count;

    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
        if (len == 0 || line[0] == '#') continue;

        /* The class/interface sections come after the vendor list. */
        if (line[0] == 'C' && line[1] == ' ') break;

        if (line[0] != '\t') {
            unsigned vid = 0;
            char name[400];
            if (sscanf(line, "%4x %399[^\r\n]", &vid, name) == 2) {
                current_vid = (uint16_t)vid;
                uv_trim(name);
                uv_add_vendor(current_vid, name);
            }
            continue;
        }

        /* Two tabs are interface names; one tab is a device. */
        if (line[1] == '\t') continue;
        unsigned pid = 0;
        char name[400];
        if (current_vid && sscanf(line + 1, "%4x %399[^\r\n]", &pid, name) == 2) {
            uv_trim(name);
            uv_add_product(current_vid, (uint16_t)pid, name);
        }
    }
    fclose(f);
    return g_product_count > before;
}

static bool uv_try_path(const char *path) {
    if (!path || !*path) return false;
    uv_clear_external();
    if (!uv_parse_ids(path)) {
        uv_clear_external();
        return false;
    }
    snprintf(g_source, sizeof g_source, "%s (%d vendors, %d products)", path,
             g_vendor_count, g_product_count);
    return true;
}

static bool uv_try_candidates(void) {
    char exe_ids[512] = "";
#ifdef _WIN32
    char exe[512];
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    if (n > 0 && n < sizeof exe) {
        char *slash = strrchr(exe, '\\');
        if (slash) {
            *slash = 0;
            snprintf(exe_ids, sizeof exe_ids, "%s\\usb.ids", exe);
        }
    }
#else
    char exe[512];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            snprintf(exe_ids, sizeof exe_ids, "%s/usb.ids", exe);
        }
    }
#endif

    char appdata_ids[512] = "";
    const char *appdata = getenv("APPDATA");
    if (appdata && *appdata) {
        snprintf(appdata_ids, sizeof appdata_ids, "%s\\usb-viewr\\usb.ids", appdata);
    }

    const char *paths[] = {
        "usb.ids",
        exe_ids,
        appdata_ids,
        "/usr/share/hwdata/usb.ids",
        "/usr/share/misc/usb.ids",
        "/usr/share/usb.ids",
    };
    for (int i = 0; i < (int)(sizeof paths / sizeof paths[0]); i++) {
        if (uv_try_path(paths[i])) return true;
    }
    return false;
}

bool uv_usb_ids_init(void) {
    if (g_initialized) return g_product_count > 0;
    g_initialized = true;
    if (uv_try_candidates()) return true;
    g_source[0] = 0;
    snprintf(g_source, sizeof g_source, "built-in table (%d products)",
             (int)(sizeof g_builtin_products / sizeof g_builtin_products[0]));
    return false;
}

void uv_usb_ids_shutdown(void) {
    uv_clear_external();
    g_initialized = false;
    snprintf(g_source, sizeof g_source, "built-in table");
}

const char *uv_usb_ids_source(void) {
    return g_source;
}

const char *uv_usb_vendor_name(uint16_t vid) {
    for (int i = 0; i < g_vendor_count; i++) {
        if (g_vendors[i].vid == vid) return g_vendors[i].name;
    }
    for (int i = 0; i < (int)(sizeof g_builtin_vendors / sizeof g_builtin_vendors[0]); i++) {
        if (g_builtin_vendors[i].vid == vid) return g_builtin_vendors[i].name;
    }
    return NULL;
}

const char *uv_usb_product_name(uint16_t vid, uint16_t pid) {
    for (int i = 0; i < g_product_count; i++) {
        if (g_products[i].vid == vid && g_products[i].pid == pid) return g_products[i].name;
    }
    for (int i = 0; i < (int)(sizeof g_builtin_products / sizeof g_builtin_products[0]); i++) {
        if (g_builtin_products[i].vid == vid && g_builtin_products[i].pid == pid)
            return g_builtin_products[i].name;
    }
    return NULL;
}
