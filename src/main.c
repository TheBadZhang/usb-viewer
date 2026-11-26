/*
 * USB View - a USB topology and descriptor inspector drawn entirely with CUI.
 *
 * CUI comes from the third_party/cui submodule and is built as a static xmake
 * target; device enumeration comes from libusb.
 */
#include <cui/cui.h>
#include <cui/cui_app.h>

#include "usb_model.h"
#include "usb_ids.h"

#include <libusb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#define UV_DESC_MAX 4096
#define UV_TOPO_MAX (UV_MAX_DEVICES + 32)
#define UV_REFRESH_SECONDS 2.0

typedef enum uv_lang {
    UV_LANG_EN = 0,
    UV_LANG_ZH = 1
} uv_lang;

typedef enum uv_selection {
    UV_SELECT_NONE = 0,
    UV_SELECT_DEVICE,
    UV_SELECT_BUS
} uv_selection;

typedef struct usb_viewer {
    uv_model model;
    cui_app *app;

    uv_selection selection;
    char selected_key[96];
    int selected_index;
    int selected_bus;

    int tab;
    char search[96];
    bool auto_refresh;
    bool request_refresh;
    bool initialized;
    double last_scan_ui;
    int theme_mode;
    int lang;
    bool show_logs;

    /* topology tree */
    cui_tree_node topo_nodes[UV_TOPO_MAX];
    int topo_count;
    int topo_root;
    int topo_dev[UV_TOPO_MAX];
    int topo_bus[UV_TOPO_MAX];
    /* topo_dev indexes the snapshot, which is replaced on every scan; topo_key
     * stays valid so expanded/selected nodes survive a hotplug rebuild. */
    char topo_key[UV_TOPO_MAX][96];
    char topo_name[UV_TOPO_MAX][160];
    char topo_vidpid[UV_TOPO_MAX][16];
    char topo_class[UV_TOPO_MAX][40];
    char topo_speed[UV_TOPO_MAX][16];
    char topo_port[UV_TOPO_MAX][24];
    const char *topo_icon[UV_TOPO_MAX];
    bool topo_dirty;
    int topo_cursor;
    cui_table_sort sort;

    /* descriptor tree for the selected device */
    cui_tree_node desc_nodes[UV_DESC_MAX];
    int desc_count;
    int desc_root;
    char desc_c0[UV_DESC_MAX][160];
    char desc_c1[UV_DESC_MAX][160];
    char desc_c2[UV_DESC_MAX][220];
    const char *desc_icon[UV_DESC_MAX];
    char desc_key[96];

    /* JSON report of the selection */
    char json[UV_JSON_MAX];
    char json_key[96];
} usb_viewer;

static usb_viewer g_viewer;
static int g_lang = UV_LANG_EN;

/* ------------------------------------------------------------------------ */
/* helpers                                                                  */
/* ------------------------------------------------------------------------ */

static const char *tr(const char *en, const char *zh) {
    return g_lang == UV_LANG_ZH ? zh : en;
}

static const char *speed_word(int i) {
    static const char *en[] = { "low", "full", "high", "super", "super+" };
    static const char *zh[] = { "低速", "全速", "高速", "超速", "超速+" };
    return g_lang == UV_LANG_ZH ? zh[i] : en[i];
}

/* Chinese only when the OS UI/preferred language is Chinese; anything else
 * falls back to English. */
static int detect_system_language(void) {
#ifdef _WIN32
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE ? UV_LANG_ZH : UV_LANG_EN;
#elif defined(__APPLE__)
    bool zh = false;
    CFArrayRef languages = CFLocaleCopyPreferredLanguages();
    if (languages && CFArrayGetCount(languages) > 0) {
        CFStringRef first = (CFStringRef)CFArrayGetValueAtIndex(languages, 0);
        char code[64] = { 0 };
        if (first && CFStringGetCString(first, code, sizeof code, kCFStringEncodingUTF8)) {
            zh = strncmp(code, "zh", 2) == 0;
        }
    }
    if (languages) CFRelease(languages);
    return zh ? UV_LANG_ZH : UV_LANG_EN;
#else
    const char *vars[] = { "LC_ALL", "LC_MESSAGES", "LANGUAGE", "LANG" };
    for (int i = 0; i < (int)(sizeof vars / sizeof vars[0]); i++) {
        const char *value = getenv(vars[i]);
        if (value && *value) {
            return strncmp(value, "zh", 2) == 0 ? UV_LANG_ZH : UV_LANG_EN;
        }
    }
    return UV_LANG_EN;
#endif
}

static bool text_contains_ci(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    for (const char *p = haystack; *p; ++p) {
        const char *h = p;
        const char *n = needle;
        while (*h && *n) {
            unsigned char a = (unsigned char)*h;
            unsigned char b = (unsigned char)*n;
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
            if (a != b) break;
            h++;
            n++;
        }
        if (!*n) return true;
    }
    return false;
}

static void format_port_path(const uv_device *d, char *out, size_t cap) {
    uv_format_port_path(d, out, cap, '.');
}

static void format_port_path_dash(const uv_device *d, char *out, size_t cap) {
    uv_format_port_path(d, out, cap, '-');
}

static void speed_text(int speed, char *out, size_t cap) {
    uv_format_speed_mbps(speed, out, cap);
}

static void hex_line(const uint8_t *data, int len, char *out, size_t cap, int max_bytes) {
    out[0] = 0;
    size_t used = 0;
    int n = len < max_bytes ? len : max_bytes;
    for (int i = 0; i < n && used + 4 < cap; i++) {
        used += (size_t)snprintf(out + used, cap - used, i ? " %02x" : "%02x", data[i]);
    }
    if (n < len) snprintf(out + used, cap - used, " ...");
}

/* The built-in Inter/Geist fonts have no CJK glyphs; the UI can be switched to
 * Chinese, so load a system CJK fallback when one is installed. */
static bool try_fallback_font(cui_ctx *ui, const char *path) {
    cui_font font = cui_font_load_file(ui, path);
    if (font < 0) return false;
    cui_font_add_fallback(ui, CUI_FONT_BODY, font);
    cui_font_add_fallback(ui, CUI_FONT_MEDIUM, font);
    cui_font_add_fallback(ui, CUI_FONT_DISPLAY, font);
    cui_font_add_fallback(ui, CUI_FONT_MONO, font);
    return true;
}

static void load_fallback_fonts(cui_ctx *ui) {
#ifdef _WIN32
    const char *windir = getenv("WINDIR");
    const char *names[] = { "simhei.ttf", "Deng.ttf", "simkai.ttf", "msyh.ttc" };
    char path[512];
    for (int i = 0; i < (int)(sizeof names / sizeof names[0]); i++) {
        snprintf(path, sizeof path, "%s\\Fonts\\%s", windir && *windir ? windir : "C:\\Windows", names[i]);
        if (try_fallback_font(ui, path)) return;
    }
#elif defined(__APPLE__)
    static const char *paths[] = {
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Medium.ttc",
        "/System/Library/Fonts/STHeiti Light.ttc",
        "/System/Library/Fonts/Supplemental/Songti.ttc",
    };
    for (int i = 0; i < (int)(sizeof paths / sizeof paths[0]); i++) {
        if (try_fallback_font(ui, paths[i])) return;
    }
#else
    static const char *paths[] = {
        "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
    };
    for (int i = 0; i < (int)(sizeof paths / sizeof paths[0]); i++) {
        if (try_fallback_font(ui, paths[i])) return;
    }
#endif
}

static void bos_cap_text(const uv_bos_cap *bc, char *out, size_t cap) {
    out[0] = 0;
    size_t used = 0;
    if (bc->type == 2 && bc->byte_count >= 7) {
        unsigned attributes = (unsigned)bc->bytes[3] | ((unsigned)bc->bytes[4] << 8) |
                              ((unsigned)bc->bytes[5] << 16) | ((unsigned)bc->bytes[6] << 24);
        used += (size_t)snprintf(out + used, cap - used,
                                 tr("LPM %s, attributes 0x%08x", "LPM %s，属性 0x%08x"),
                                 (attributes & 0x2) ? tr("supported", "支持") :
                                                      tr("not supported", "不支持"), attributes);
    } else if (bc->type == 3 && bc->byte_count >= 10) {
        unsigned speeds = (unsigned)bc->bytes[4] | ((unsigned)bc->bytes[5] << 8);
        used += (size_t)snprintf(out + used, cap - used, "%s", tr("speeds", "速率"));
        bool first = true;
        for (int i = 0; i < 5; i++) {
            if (!(speeds & (1u << i))) continue;
            used += (size_t)snprintf(out + used, cap - used, "%s%s", first ? " " : "/", speed_word(i));
            first = false;
        }
        used += (size_t)snprintf(out + used, cap - used,
                                 tr(", U1 exit %u us, U2 exit %u us, attributes 0x%02x",
                                    "，U1 退出 %u us，U2 退出 %u us，属性 0x%02x"),
                                 (unsigned)bc->bytes[7],
                                 (unsigned)bc->bytes[8] | ((unsigned)bc->bytes[9] << 8),
                                 (unsigned)bc->bytes[3]);
    } else if (bc->type == 4 && bc->byte_count >= 19) {
        const uint8_t *u = &bc->bytes[3];
        used += (size_t)snprintf(out + used, cap - used,
                                 tr("container %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                                    "容器 %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x"),
                                 u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6],
                                 u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    } else {
        used += (size_t)snprintf(out + used, cap - used, "%s", tr("type-specific data", "类型相关数据"));
    }
    char hex[96];
    hex_line(bc->bytes, bc->byte_count, hex, sizeof hex, 12);
    snprintf(out + used, cap - used, " - %s", hex);
}

static void hub_text(const uint8_t *h, int len, char *out, size_t cap) {
    out[0] = 0;
    if (len < 7) {
        snprintf(out, cap, "%s", tr("short descriptor", "描述符过短"));
        return;
    }
    unsigned chars = (unsigned)h[3] | ((unsigned)h[4] << 8);
    snprintf(out, cap,
             tr("%u port(s), characteristics 0x%04x, power-on delay %u, current %u mA",
                "%u 个端口，特性 0x%04x，上电延迟 %u，电流 %u mA"),
             (unsigned)h[2], chars, (unsigned)h[5], (unsigned)h[6]);
}

static const char *class_icon(int cls) {
    switch (cls) {
    case 0x01: return CUI_ICON_MUSIC;
    case 0x02: return CUI_ICON_RADIO;
    case 0x03: return CUI_ICON_KEYBOARD;
    case 0x06: return CUI_ICON_CAMERA;
    case 0x07: return CUI_ICON_PRINTER;
    case 0x08: return CUI_ICON_DATABASE;
    case 0x09: return CUI_ICON_LAYERS;
    case 0x0b: return CUI_ICON_CREDIT_CARD;
    case 0x0e: return CUI_ICON_VIDEO;
    case 0xdc: return CUI_ICON_BUG;
    case 0xe0: return CUI_ICON_WIFI;
    case 0xff: return CUI_ICON_CPU;
    default: return CUI_ICON_BOX;
    }
}

static cui_tone speed_tone(int speed) {
    switch (speed) {
    case LIBUSB_SPEED_LOW: return CUI_TONE_WARNING;
    case LIBUSB_SPEED_HIGH: return CUI_TONE_INFO;
    case LIBUSB_SPEED_SUPER:
    case LIBUSB_SPEED_SUPER_PLUS: return CUI_TONE_SUCCESS;
    default: return CUI_TONE_NEUTRAL;
    }
}

static const char *descriptor_note(int err, bool opened) {
    return opened ? libusb_error_name(err) : tr("device handle not available", "设备句柄不可用");
}

static bool device_matches(const uv_device *d, const char *query) {
    if (!query || !*query) return true;
    char ids[16];
    snprintf(ids, sizeof ids, "%04x:%04x", d->vid, d->pid);
    return text_contains_ci(d->label, query) ||
           text_contains_ci(d->manufacturer, query) ||
           text_contains_ci(d->product, query) ||
           text_contains_ci(d->serial, query) ||
           text_contains_ci(ids, query) ||
           text_contains_ci(d->location, query) ||
           text_contains_ci(uv_class_name(d->class_code), query) ||
           text_contains_ci(d->key, query);
}

static unsigned long snapshot_signature(const uv_snapshot *s) {
    unsigned long h = 2166136261u;
    for (int i = 0; i < s->count; i++) {
        const uv_device *d = &s->devices[i];
        const char *parts[] = { d->key, d->label, d->location };
        for (int p = 0; p < 3; p++) {
            for (const unsigned char *c = (const unsigned char *)parts[p]; *c; ++c) {
                h = (h ^ *c) * 16777619u;
            }
        }
        h = (h ^ (unsigned)d->bus) * 16777619u;
        h = (h ^ (unsigned)d->address) * 16777619u;
        h = (h ^ (unsigned)d->speed) * 16777619u;
        h = (h ^ (unsigned)d->class_code) * 16777619u;
        h = (h ^ (unsigned)(d->parent + 1)) * 16777619u;
    }
    h = (h ^ (unsigned)s->count) * 16777619u;
    return h;
}

static void field(cui_ctx *ui, const char *name, const char *value) {
    cui_column(ui, .gap = 1, .width = CUI_FILL) {
        cui_muted(ui, name);
        cui_text(ui, value && *value ? value : "-");
    }
}

static void fieldf(cui_ctx *ui, const char *name, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    field(ui, name, buf);
}

static void format_clock(long long when, char *out, size_t cap) {
    if (when <= 0) {
        snprintf(out, cap, "-");
        return;
    }
    time_t t = (time_t)when;
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(out, cap, "%H:%M:%S", &tmv);
}

/* ------------------------------------------------------------------------ */
/* selection, JSON and descriptors                                          */
/* ------------------------------------------------------------------------ */

static void build_json(usb_viewer *v) {
    v->json[0] = 0;
    v->json_key[0] = 0;
    if (v->selection == UV_SELECT_DEVICE) {
        const uv_device *d = uv_model_find_device(&v->model, v->selected_key);
        if (d) {
            uv_build_json(&v->model, d, v->json, sizeof v->json);
            snprintf(v->json_key, sizeof v->json_key, "%s", d->key);
        }
    } else if (v->selection == UV_SELECT_BUS) {
        uv_build_bus_json(&v->model, v->selected_bus, v->json, sizeof v->json);
        snprintf(v->json_key, sizeof v->json_key, "bus:%d", v->selected_bus);
    }
}

static int desc_add(usb_viewer *v, int parent, const char *c0, const char *c1,
                    const char *c2, const char *icon) {
    if (v->desc_count >= UV_DESC_MAX) return -1;
    int n = v->desc_count++;
    v->desc_nodes[n].parent = parent;
    v->desc_nodes[n].first_child = -1;
    v->desc_nodes[n].next_sibling = -1;
    v->desc_nodes[n].flags = 0;
    if (parent >= 0) {
        int *link = &v->desc_nodes[parent].first_child;
        while (*link >= 0) link = &v->desc_nodes[*link].next_sibling;
        *link = n;
        v->desc_nodes[parent].flags |= CUI_TREE_HAS_CHILDREN;
    }
    snprintf(v->desc_c0[n], sizeof v->desc_c0[n], "%s", c0 ? c0 : "");
    snprintf(v->desc_c1[n], sizeof v->desc_c1[n], "%s", c1 ? c1 : "");
    snprintf(v->desc_c2[n], sizeof v->desc_c2[n], "%s", c2 ? c2 : "");
    v->desc_icon[n] = icon ? icon : CUI_ICON_BOX;
    return n;
}

static void build_descriptors(usb_viewer *v) {
    v->desc_count = 0;
    v->desc_root = -1;
    v->desc_key[0] = 0;
    const uv_device *d = uv_model_find_device(&v->model, v->selected_key);
    if (!d) return;

    snprintf(v->desc_key, sizeof v->desc_key, "%s", d->key);
    char b1[160], b2[240], b3[280], bcd[16], bcd2[16], hex[320], port[32];

    int root = desc_add(v, -1, d->label, d->location, tr("USB device", "USB 设备"),
                        class_icon(d->class_code));
    if (root < 0) return;
    v->desc_nodes[root].flags |= CUI_TREE_OPEN;

    uv_format_bcd(d->usb_version, bcd, sizeof bcd);
    uv_format_bcd(d->device_version, bcd2, sizeof bcd2);
    snprintf(b1, sizeof b1, tr("USB %s - device %s", "USB %s - 设备 %s"), bcd, bcd2);
    snprintf(b2, sizeof b2, tr("VID:PID %04x:%04x - class %s (0x%02x) - max packet %u",
                               "VID:PID %04x:%04x - 类 %s (0x%02x) - 最大包 %u"),
             d->vid, d->pid, uv_class_name(d->class_code), (unsigned)d->class_code,
             (unsigned)d->max_packet0);
    int dd = desc_add(v, root, tr("Device descriptor", "设备描述符"), b1, b2, CUI_ICON_FILE_TEXT);
    if (dd >= 0) {
        v->desc_nodes[dd].flags |= CUI_TREE_OPEN;
        desc_add(v, dd, tr("Descriptor header", "描述符头部"), "bLength 18, bDescriptorType 1",
                 tr("DEVICE descriptor", "DEVICE 描述符"), CUI_ICON_FILE_TEXT);
        snprintf(b1, sizeof b1, "bcdUSB %s", bcd);
        desc_add(v, dd, tr("USB version", "USB 版本"), b1,
                 tr("USB specification release", "USB 规范版本"), CUI_ICON_INFO);
        snprintf(b1, sizeof b1, "bcdDevice %s", bcd2);
        desc_add(v, dd, tr("Device version", "设备版本"), b1,
                 tr("Device release number", "设备发布号"), CUI_ICON_INFO);
        snprintf(b1, sizeof b1, "%s (0x%02x)", uv_class_name(d->class_code),
                 (unsigned)d->class_code);
        snprintf(b2, sizeof b2, tr("subclass 0x%02x - protocol 0x%02x",
                                   "子类 0x%02x - 协议 0x%02x"),
                 (unsigned)d->subclass, (unsigned)d->protocol);
        desc_add(v, dd, tr("Class", "类"), b1, b2, class_icon(d->class_code));
        snprintf(b1, sizeof b1, "idVendor 0x%04x", d->vid);
        snprintf(b2, sizeof b2, "idProduct 0x%04x", d->pid);
        desc_add(v, dd, tr("Vendor / product ID", "厂商 / 产品 ID"), b1, b2, CUI_ICON_TAG);
        snprintf(b1, sizeof b1, "iManufacturer %u, iProduct %u, iSerialNumber %u",
                 (unsigned)d->i_manufacturer, (unsigned)d->i_product, (unsigned)d->i_serial);
        desc_add(v, dd, tr("String indexes", "字符串索引"), b1,
                 tr("Indexes into the string descriptor table", "字符串描述符表中的索引"),
                 CUI_ICON_TYPE);
        snprintf(b1, sizeof b1, "bMaxPacketSize0 %u", (unsigned)d->max_packet0);
        snprintf(b2, sizeof b2, "bNumConfigurations %u", (unsigned)d->num_configs);
        desc_add(v, dd, tr("Packet / configurations", "包大小 / 配置数"), b1, b2, CUI_ICON_BOX);
        hex_line(d->raw_desc, (int)sizeof d->raw_desc, hex, sizeof hex, 18);
        desc_add(v, dd, tr("Raw descriptor", "原始描述符"), tr("18 bytes", "18 字节"), hex,
                 CUI_ICON_TERMINAL);
    }

    if (d->config_ok) {
        for (int c = 0; c < d->config_count; c++) {
            const uv_config *cfg = &d->configs[c];
            snprintf(b1, sizeof b1, tr("%d interface(s) - %s - %u mA",
                                       "%d 个接口 - %s - %u mA"),
                     cfg->num_interfaces,
                     (cfg->attributes & 0x40) ? tr("self powered", "自供电") :
                                                tr("bus powered", "总线供电"),
                     (unsigned)cfg->max_power * 2);
            snprintf(b2, sizeof b2, "bConfigurationValue %u - bmAttributes 0x%02x - iConfiguration %d%s%s",
                     (unsigned)cfg->value, (unsigned)cfg->attributes, cfg->string_index,
                     cfg->name[0] ? " - " : "", cfg->name);
            int cn = desc_add(v, root, tr("Configuration", "配置"), b1, b2, CUI_ICON_LAYERS);
            if (cn < 0) break;
            snprintf(v->desc_c0[cn], sizeof v->desc_c0[cn], tr("Configuration %u", "配置 %u"),
                     (unsigned)cfg->value);
            v->desc_nodes[cn].flags |= CUI_TREE_OPEN;

            snprintf(b1, sizeof b1, "bLength %u, bDescriptorType %u",
                     (unsigned)cfg->length, (unsigned)cfg->descriptor_type);
            snprintf(b2, sizeof b2, "wTotalLength %u", (unsigned)cfg->total_length);
            desc_add(v, cn, tr("Descriptor header", "描述符头部"), b1, b2, CUI_ICON_LAYERS);
            snprintf(b1, sizeof b1, "bmAttributes 0x%02x", (unsigned)cfg->attributes);
            snprintf(b2, sizeof b2, tr("%s - remote wakeup %s - reserved bit %u",
                                       "%s - 远程唤醒 %s - 保留位 %u"),
                     (cfg->attributes & 0x40) ? tr("self powered", "自供电") :
                                                tr("bus powered", "总线供电"),
                     (cfg->attributes & 0x20) ? tr("enabled", "已启用") :
                                                tr("disabled", "已禁用"),
                     (unsigned)((cfg->attributes >> 7) & 1));
            desc_add(v, cn, tr("Attributes", "属性"), b1, b2, CUI_ICON_INFO);
            snprintf(b3, sizeof b3, "bMaxPower %u - %u mA",
                     (unsigned)cfg->max_power, (unsigned)cfg->max_power * 2);
            desc_add(v, cn, tr("Power", "供电"), tr("bMaxPower in 2 mA units", "bMaxPower，单位 2 mA"),
                     b3, CUI_ICON_ZAP);
            snprintf(b1, sizeof b1, "iConfiguration %d", cfg->string_index);
            desc_add(v, cn, tr("String index", "字符串索引"), b1, cfg->name[0] ? cfg->name : "-",
                     CUI_ICON_TYPE);
            if (cfg->extra_length > 0) {
                hex_line(cfg->extra, cfg->extra_length, hex, sizeof hex, 24);
                snprintf(b1, sizeof b1, tr("%d byte(s)", "%d 字节"), cfg->extra_length);
                desc_add(v, cn, tr("Extra descriptors", "额外描述符"), b1, hex, CUI_ICON_CODE);
            }

            for (int u = 0; u < cfg->interface_count; u++) {
                const uv_interface *itf = &cfg->interfaces[u];
                char label[64];
                if (itf->alternate) snprintf(label, sizeof label,
                                             tr("Interface %u alt %u", "接口 %u 备用设置 %u"),
                                             (unsigned)itf->number, (unsigned)itf->alternate);
                else snprintf(label, sizeof label, tr("Interface %u", "接口 %u"),
                              (unsigned)itf->number);
                snprintf(b1, sizeof b1, "%s (%02x/%02x/%02x)", uv_class_name(itf->class_code),
                         (unsigned)itf->class_code, (unsigned)itf->subclass, (unsigned)itf->protocol);
                snprintf(b2, sizeof b2, tr("%u endpoint(s) - iInterface %d%s%s",
                                           "%u 个端点 - iInterface %d%s%s"),
                         (unsigned)itf->endpoint_total, itf->string_index,
                         itf->name[0] ? " - " : "", itf->name);
                int in = desc_add(v, cn, label, b1, b2, class_icon(itf->class_code));
                if (in < 0) break;
                v->desc_nodes[in].flags |= CUI_TREE_OPEN;

                snprintf(b1, sizeof b1, "bLength %u, bDescriptorType %u",
                         (unsigned)itf->length, (unsigned)itf->descriptor_type);
                snprintf(b2, sizeof b2, "bInterfaceNumber %u - bAlternateSetting %u - bNumEndpoints %u",
                         (unsigned)itf->number, (unsigned)itf->alternate,
                         (unsigned)itf->endpoint_total);
                desc_add(v, in, tr("Descriptor header", "描述符头部"), b1, b2, CUI_ICON_BOX);
                snprintf(b1, sizeof b1, "%s (0x%02x)", uv_class_name(itf->class_code),
                         (unsigned)itf->class_code);
                snprintf(b2, sizeof b2, tr("subclass 0x%02x - protocol 0x%02x",
                                           "子类 0x%02x - 协议 0x%02x"),
                         (unsigned)itf->subclass, (unsigned)itf->protocol);
                desc_add(v, in, tr("Class", "类"), b1, b2, class_icon(itf->class_code));
                snprintf(b1, sizeof b1, "iInterface %d", itf->string_index);
                desc_add(v, in, tr("String index", "字符串索引"), b1,
                         itf->name[0] ? itf->name : "-", CUI_ICON_TYPE);
                if (itf->extra_length > 0) {
                    hex_line(itf->extra, itf->extra_length, hex, sizeof hex, 24);
                    snprintf(b1, sizeof b1, tr("%d byte(s)", "%d 字节"), itf->extra_length);
                    desc_add(v, in, tr("Extra descriptors", "额外描述符"), b1, hex, CUI_ICON_CODE);
                }

                for (int e = 0; e < itf->endpoint_count; e++) {
                    const uv_endpoint *ep = &itf->endpoints[e];
                    snprintf(label, sizeof label, tr("Endpoint 0x%02x", "端点 0x%02x"),
                             (unsigned)ep->address);
                    snprintf(b1, sizeof b1, "%s %s", uv_endpoint_type_name(ep->attributes),
                             uv_endpoint_dir_name(ep->address));
                    snprintf(b2, sizeof b2, "wMaxPacketSize %u - bInterval %u",
                             (unsigned)ep->max_packet, (unsigned)ep->interval);
                    int en = desc_add(v, in, label, b1, b2,
                                      (ep->address & 0x80) ? CUI_ICON_ARROW_UP : CUI_ICON_ARROW_DOWN);
                    if (en < 0) continue;
                    v->desc_nodes[en].flags |= CUI_TREE_OPEN;

                    snprintf(b1, sizeof b1, "bLength %u, bDescriptorType %u",
                             (unsigned)ep->length, (unsigned)ep->descriptor_type);
                    snprintf(b2, sizeof b2, tr("bEndpointAddress 0x%02x - endpoint %u, %s",
                                               "bEndpointAddress 0x%02x - 端点 %u，%s"),
                             (unsigned)ep->address, (unsigned)(ep->address & 0x0f),
                             uv_endpoint_dir_name(ep->address));
                    desc_add(v, en, tr("Addressing", "寻址"), b1, b2, CUI_ICON_MAP_PIN);
                    snprintf(b1, sizeof b1, "bmAttributes 0x%02x", (unsigned)ep->attributes);
                    snprintf(b2, sizeof b2, "%s - %s - %s",
                             uv_endpoint_type_name(ep->attributes),
                             uv_endpoint_sync_name(ep->attributes),
                             uv_endpoint_usage_name(ep->attributes));
                    desc_add(v, en, tr("Transfer attributes", "传输属性"), b1, b2, CUI_ICON_ZAP);
                    snprintf(b1, sizeof b1, tr("wMaxPacketSize 0x%04x (%u bytes)",
                                               "wMaxPacketSize 0x%04x（%u 字节）"),
                             (unsigned)ep->max_packet, (unsigned)ep->max_packet_size);
                    snprintf(b2, sizeof b2, tr("additional transactions %u", "额外事务 %u"),
                             (unsigned)ep->additional_transactions);
                    desc_add(v, en, tr("Packet size", "包大小"), b1, b2, CUI_ICON_BOX);
                    snprintf(b1, sizeof b1, "bInterval %u, bRefresh %u, bSynchAddress 0x%02x",
                             (unsigned)ep->interval, (unsigned)ep->refresh,
                             (unsigned)ep->synch_address);
                    snprintf(b2, sizeof b2, "%s",
                             tr("transfer interval for this endpoint", "该端点的传输间隔"));
                    desc_add(v, en, tr("Timing", "时序"), b1, b2, CUI_ICON_CLOCK);
                    if (ep->has_companion) {
                        snprintf(b1, sizeof b1, "bMaxBurst %u, bmAttributes 0x%02x",
                                 (unsigned)ep->companion_max_burst,
                                 (unsigned)ep->companion_attributes);
                        snprintf(b2, sizeof b2, "wBytesPerInterval %u",
                                 (unsigned)ep->companion_bytes_per_interval);
                        desc_add(v, en, tr("SuperSpeed companion", "SuperSpeed 伴随描述符"),
                                 b1, b2, CUI_ICON_INFO);
                    }
                    if (ep->extra_length > 0) {
                        hex_line(ep->extra, ep->extra_length, hex, sizeof hex, 24);
                        snprintf(b1, sizeof b1, tr("%d byte(s)", "%d 字节"), ep->extra_length);
                        desc_add(v, en, tr("Extra descriptors", "额外描述符"), b1, hex,
                                 CUI_ICON_CODE);
                    }
                }
            }
        }
    } else {
        desc_add(v, root, tr("Configurations unavailable", "配置不可用"),
                 tr("descriptor access", "描述符访问"),
                 d->config_error_text[0] ? d->config_error_text :
                                           tr("no configuration descriptor", "无配置描述符"),
                 CUI_ICON_TRIANGLE_ALERT);
    }

    if (d->bos_ok) {
        snprintf(b1, sizeof b1, tr("%u capability descriptor(s)", "%u 个能力描述符"),
                 (unsigned)d->bos_cap_count);
        snprintf(b2, sizeof b2, "wTotalLength 0x%04x", (unsigned)d->bos_total);
        int bn = desc_add(v, root, "BOS", b1, b2, CUI_ICON_INFO);
        if (bn >= 0) {
            v->desc_nodes[bn].flags |= CUI_TREE_OPEN;
            for (int i = 0; i < d->bos_cap_count; i++) {
                const uv_bos_cap *bc = &d->bos_caps[i];
                bos_cap_text(bc, b3, sizeof b3);
                snprintf(b1, sizeof b1, tr("type 0x%02x - %u bytes", "类型 0x%02x - %u 字节"),
                         (unsigned)bc->type, (unsigned)bc->length);
                desc_add(v, bn, uv_bos_cap_name(bc->type), b1, b3, CUI_ICON_BOX);
            }
        }
    } else {
        desc_add(v, root, "BOS", tr("not available", "不可用"),
                 descriptor_note(d->bos_error, d->opened), CUI_ICON_INFO);
    }

    if (d->qualifier_ok) {
        snprintf(b1, sizeof b1, "USB %x.%02x", (unsigned)d->qualifier[3],
                 (unsigned)d->qualifier[2]);
        snprintf(b2, sizeof b2, tr("class 0x%02x - max packet %u - %u configuration(s)",
                                   "类 0x%02x - 最大包 %u - %u 个配置"),
                 (unsigned)d->qualifier[4], (unsigned)d->qualifier[7],
                 (unsigned)d->qualifier[8]);
        int qn = desc_add(v, root, tr("Device qualifier", "设备限定符"), b1, b2,
                          CUI_ICON_CIRCLE_HELP);
        if (qn >= 0) {
            snprintf(b1, sizeof b1, "bLength %u, bDescriptorType %u",
                     (unsigned)d->qualifier[0], (unsigned)d->qualifier[1]);
            snprintf(b2, sizeof b2, "bcdUSB %x.%02x - class 0x%02x/0x%02x/0x%02x",
                     (unsigned)d->qualifier[3], (unsigned)d->qualifier[2],
                     (unsigned)d->qualifier[4], (unsigned)d->qualifier[5],
                     (unsigned)d->qualifier[6]);
            desc_add(v, qn, tr("Qualifier fields", "限定符字段"), b1, b2, CUI_ICON_CIRCLE_HELP);
            snprintf(b1, sizeof b1, "bMaxPacketSize0 %u", (unsigned)d->qualifier[7]);
            snprintf(b2, sizeof b2, "bNumConfigurations %u - bReserved 0x%02x",
                     (unsigned)d->qualifier[8], (unsigned)d->qualifier[9]);
            desc_add(v, qn, tr("Packet / configurations", "包大小 / 配置数"), b1, b2, CUI_ICON_BOX);
        }
    } else if (d->opened) {
        desc_add(v, root, tr("Device qualifier", "设备限定符"), tr("not available", "不可用"),
                 libusb_error_name(d->qualifier_error), CUI_ICON_CIRCLE_HELP);
    }

    if (d->class_code == 0x09) {
        if (d->hub_ok && d->hub_len >= 7) {
            snprintf(b1, sizeof b1, tr("%u downstream port(s)", "%u 个下行端口"),
                     (unsigned)d->hub[2]);
            snprintf(b2, sizeof b2, tr("power-on delay %u - current %u mA",
                                       "上电延迟 %u - 电流 %u mA"),
                     (unsigned)d->hub[5], (unsigned)d->hub[6]);
            int hn = desc_add(v, root, tr("Hub descriptor", "集线器描述符"), b1, b2,
                              CUI_ICON_GIT_BRANCH);
            if (hn >= 0) {
                hub_text(d->hub, d->hub_len, b3, sizeof b3);
                desc_add(v, hn, tr("Hub characteristics", "集线器特性"), "wHubCharacteristics", b3,
                         CUI_ICON_INFO);
                snprintf(b1, sizeof b1, tr("%d byte(s)", "%d 字节"), d->hub_len);
                hex_line(d->hub, d->hub_len, hex, sizeof hex, 16);
                desc_add(v, hn, tr("Raw hub descriptor", "原始集线器描述符"), b1, hex,
                         CUI_ICON_TERMINAL);
            }
        } else {
            desc_add(v, root, tr("Hub descriptor", "集线器描述符"),
                     tr("not available", "不可用"),
                     descriptor_note(d->hub_error, d->opened), CUI_ICON_GIT_BRANCH);
        }
    }

    v->desc_root = root;
}

static void select_device(usb_viewer *v, const char *key) {
    if (!key || !*key) return;
    snprintf(v->selected_key, sizeof v->selected_key, "%s", key);
    v->selection = UV_SELECT_DEVICE;
    v->selected_index = uv_model_device_index(&v->model, key);
    v->topo_dirty = true;
    build_descriptors(v);
    build_json(v);
}

static void select_bus(usb_viewer *v, int bus) {
    v->selection = UV_SELECT_BUS;
    v->selected_bus = bus;
    v->selected_key[0] = 0;
    v->selected_index = -1;
    v->topo_dirty = true;
    v->desc_count = 0;
    v->desc_root = -1;
    v->desc_key[0] = 0;
    build_json(v);
}

/* ------------------------------------------------------------------------ */
/* topology tree                                                            */
/* ------------------------------------------------------------------------ */

static int topo_compare(void *user, int a, int b);

static bool key_open(const char (*keys)[96], int count, const char *key) {
    for (int i = 0; i < count; i++) {
        if (strcmp(keys[i], key) == 0) return true;
    }
    return false;
}

static int topo_add(usb_viewer *v, int parent, const char *name, const char *vidpid,
                    const char *cls, const char *speed, const char *port,
                    const char *icon, int dev, int bus) {
    if (v->topo_count >= UV_TOPO_MAX) return -1;
    int n = v->topo_count++;
    v->topo_nodes[n].parent = parent;
    v->topo_nodes[n].first_child = -1;
    v->topo_nodes[n].next_sibling = -1;
    v->topo_nodes[n].flags = 0;
    if (parent >= 0) {
        int *link = &v->topo_nodes[parent].first_child;
        while (*link >= 0) link = &v->topo_nodes[*link].next_sibling;
        *link = n;
        v->topo_nodes[parent].flags |= CUI_TREE_HAS_CHILDREN;
    }
    snprintf(v->topo_name[n], sizeof v->topo_name[n], "%s", name ? name : "");
    snprintf(v->topo_vidpid[n], sizeof v->topo_vidpid[n], "%s", vidpid ? vidpid : "");
    snprintf(v->topo_class[n], sizeof v->topo_class[n], "%s", cls ? cls : "");
    snprintf(v->topo_speed[n], sizeof v->topo_speed[n], "%s", speed ? speed : "");
    snprintf(v->topo_port[n], sizeof v->topo_port[n], "%s", port ? port : "");
    v->topo_icon[n] = icon ? icon : CUI_ICON_BOX;
    v->topo_dev[n] = dev;
    v->topo_bus[n] = bus;
    v->topo_key[n][0] = 0;
    return n;
}

static void topo_add_device(usb_viewer *v, int dev_index, int parent,
                            const bool *keep, const char (*open_keys)[96], int open_count,
                            bool searching, bool first) {
    const uv_snapshot *s = &v->model.snap;
    const uv_device *d = &s->devices[dev_index];
    char port[24];
    format_port_path(d, port, sizeof port);
    char vidpid[16];
    snprintf(vidpid, sizeof vidpid, "%04x:%04x", d->vid, d->pid);

    int node = topo_add(v, parent, d->label, vidpid, uv_class_short(d->class_code),
                        uv_speed_short(d->speed), port, class_icon(d->class_code), dev_index, d->bus);
    if (node < 0) return;
    snprintf(v->topo_key[node], sizeof v->topo_key[node], "%s", d->key);

    bool has_children = false;
    for (int j = 0; j < s->count; j++) {
        if (!keep[j]) continue;
        if (s->devices[j].parent != dev_index) continue;
        has_children = true;
        topo_add_device(v, j, node, keep, open_keys, open_count, searching, first);
    }
    if (has_children) {
        v->topo_nodes[node].flags |= CUI_TREE_HAS_CHILDREN;
        if (searching || key_open(open_keys, open_count, d->key) || first) {
            v->topo_nodes[node].flags |= CUI_TREE_OPEN;
        }
    }
}

static void build_topology(usb_viewer *v) {
    /* remember what the user had open */
    char open_keys[UV_MAX_DEVICES][96];
    int open_count = 0;
    bool open_buses[256] = { false };
    for (int i = 0; i < v->topo_count; i++) {
        if (!(v->topo_nodes[i].flags & CUI_TREE_OPEN)) continue;
        if (v->topo_dev[i] >= 0) {
            if (v->topo_key[i][0] && open_count < UV_MAX_DEVICES) {
                snprintf(open_keys[open_count++], 96, "%s", v->topo_key[i]);
            }
        } else if (v->topo_bus[i] >= 0) {
            open_buses[v->topo_bus[i] & 0xff] = true;
        }
    }
    bool first = v->topo_count == 0;
    bool searching = v->search[0] != 0;

    v->topo_count = 0;
    v->topo_root = -1;

    const uv_snapshot *s = &v->model.snap;
    bool keep[UV_MAX_DEVICES];
    for (int i = 0; i < s->count; i++) {
        keep[i] = !searching || device_matches(&s->devices[i], v->search);
    }
    if (searching) {
        for (int i = 0; i < s->count; i++) {
            if (!keep[i]) continue;
            int p = s->devices[i].parent;
            int guard = 0;
            while (p >= 0 && !keep[p] && guard++ < 32) {
                keep[p] = true;
                p = s->devices[p].parent;
            }
        }
    }

    int buses[256];
    int bus_count = 0;
    bool seen[256] = { false };
    for (int i = 0; i < s->count; i++) {
        if (!keep[i]) continue;
        uint8_t b = s->devices[i].bus;
        if (!seen[b]) {
            seen[b] = true;
            buses[bus_count++] = b;
        }
    }
    for (int i = 1; i < bus_count; i++) {
        int value = buses[i];
        int j = i - 1;
        while (j >= 0 && buses[j] > value) {
            buses[j + 1] = buses[j];
            j--;
        }
        buses[j + 1] = value;
    }

    for (int b = 0; b < bus_count; b++) {
        int bus = buses[b];
        char name[32];
        snprintf(name, sizeof name, tr("Bus %03u", "总线 %03u"), (unsigned)bus);
        int bus_node = topo_add(v, -1, name, "", tr("USB bus", "USB 总线"), "", "",
                                CUI_ICON_SERVER, -1, bus);
        if (bus_node < 0) break;
        if (searching || first || open_buses[bus & 0xff]) {
            v->topo_nodes[bus_node].flags |= CUI_TREE_OPEN;
        }
        for (int i = 0; i < s->count; i++) {
            if (!keep[i] || s->devices[i].bus != bus) continue;
            int p = s->devices[i].parent;
            if (p >= 0 && keep[p] && s->devices[p].bus == bus) continue;
            topo_add_device(v, i, bus_node, keep, open_keys, open_count, searching, first);
        }
    }

    /* link top level nodes in order */
    int prev = -1;
    for (int i = 0; i < v->topo_count; i++) {
        if (v->topo_nodes[i].parent >= 0) continue;
        if (prev >= 0) v->topo_nodes[prev].next_sibling = i;
        else v->topo_root = i;
        prev = i;
    }
    if (v->topo_root < 0) v->topo_root = 0;

    if (v->topo_count > 0) {
        v->topo_root = cui_tree_sort(v->topo_nodes, v->topo_count, v->topo_root,
                                     topo_compare, v);
    }
    v->topo_dirty = false;
}

static void apply_topology_selection(usb_viewer *v) {
    v->topo_cursor = -1;
    for (int i = 0; i < v->topo_count; i++) {
        v->topo_nodes[i].flags &= ~CUI_TREE_SELECTED;
        if (v->selection == UV_SELECT_DEVICE && v->topo_dev[i] >= 0) {
            if (strcmp(v->topo_key[i], v->selected_key) == 0) {
                v->topo_nodes[i].flags |= CUI_TREE_SELECTED;
                v->topo_cursor = i;
            }
        } else if (v->selection == UV_SELECT_BUS && v->topo_dev[i] < 0 &&
                   v->topo_bus[i] == v->selected_bus) {
            v->topo_nodes[i].flags |= CUI_TREE_SELECTED;
            v->topo_cursor = i;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* scan and refresh                                                         */
/* ------------------------------------------------------------------------ */

static void do_scan(usb_viewer *v, bool manual) {
    unsigned long before = snapshot_signature(&v->model.snap);
    uv_model_scan(&v->model, v->last_scan_ui);
    unsigned long after = snapshot_signature(&v->model.snap);
    if (manual || before != after) v->topo_dirty = true;

    if (v->selection == UV_SELECT_DEVICE) {
        const uv_device *d = uv_model_find_device(&v->model, v->selected_key);
        if (!d) {
            int best = -1;
            int best_score = -1;
            for (int i = 0; i < v->model.snap.count; i++) {
                const uv_device *c = &v->model.snap.devices[i];
                int score = (c->opened ? 100 : 0) + (c->product[0] ? 10 : 0) + c->config_count * 5;
                for (int k = 0; k < c->config_count; k++) score += c->configs[k].interface_count;
                if (c->class_code == 0x09) score -= 50;
                if (score > best_score) {
                    best_score = score;
                    best = i;
                }
            }
            if (best >= 0) select_device(v, v->model.snap.devices[best].key);
            else {
                v->selection = UV_SELECT_NONE;
                v->selected_key[0] = 0;
                v->selected_index = -1;
                v->desc_count = 0;
                v->desc_root = -1;
                v->desc_key[0] = 0;
                v->json[0] = 0;
            }
        } else {
            v->selected_index = uv_model_device_index(&v->model, v->selected_key);
            if (manual || strcmp(v->desc_key, v->selected_key) != 0 || v->desc_count == 0) {
                build_descriptors(v);
            }
        }
    } else if (v->selection == UV_SELECT_NONE && v->model.snap.count > 0) {
        int best = 0;
        int best_score = -1;
        for (int i = 0; i < v->model.snap.count; i++) {
            const uv_device *c = &v->model.snap.devices[i];
            int score = (c->opened ? 100 : 0) + (c->product[0] ? 10 : 0) + c->config_count * 5;
            for (int k = 0; k < c->config_count; k++) score += c->configs[k].interface_count;
            if (c->class_code == 0x09) score -= 50;
            if (score > best_score) {
                best_score = score;
                best = i;
            }
        }
        select_device(v, v->model.snap.devices[best].key);
    }
    build_json(v);
    if (v->topo_dirty) build_topology(v);
}

/* ------------------------------------------------------------------------ */
/* drawing: header, tree, details                                           */
/* ------------------------------------------------------------------------ */

static void apply_theme(cui_ctx *ui, usb_viewer *v) {
    if (v->theme_mode == 2) {
        cui_app_follow_system_theme(NULL, true);
    } else {
        cui_app_follow_system_theme(NULL, false);
        cui_set_theme(ui, v->theme_mode == 1 ? CUI_THEME_DARK : CUI_THEME_LIGHT);
    }
}

static void apply_language(usb_viewer *v, int lang) {
    if (lang < 0 || lang > 1) return;
    v->lang = lang;
    g_lang = lang;
    if (v->app) cui_app_set_title(v->app, tr("USB View - CUI", "USB 视图 - CUI"));
    if (v->selection == UV_SELECT_DEVICE && v->selected_key[0]) build_descriptors(v);
    build_topology(v);
}

static void draw_header(cui_ctx *ui, usb_viewer *v) {
    cui_row(ui, .width = CUI_FILL, .pad_x = 18, .pad_y = 10, .gap = 10,
            .align = CUI_ALIGN_CENTER, .bg = CUI_COLOR_SURFACE,
            .border = 1, .border_color = CUI_COLOR_BORDER) {
        cui_box(ui, .width = CUI_PX(30), .height = CUI_PX(30), .radius = 8,
                .bg = CUI_COLOR_FOREGROUND, .dir = CUI_STACK,
                .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
            cui_icon(ui, CUI_ICON_CPU, 16, CUI_COLOR_BACKGROUND);
        }
        cui_text(ui, "USB View", .font = CUI_FONT_MEDIUM, .size = 15, .nowrap = true);
        cui_badge(ui, "CUI " CUI_VERSION_STRING, .size = CUI_SIZE_SM, .tone = CUI_TONE_ACCENT);
        cui_badge(ui, tr("xmake package", "xmake 包"), .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);

        cui_spacer(ui);

        if (cui_button(ui, tr("Refresh", "刷新"), .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM))
            v->request_refresh = true;
        cui_switch(ui, tr("Auto refresh", "自动刷新"), &v->auto_refresh);

        static const char *const language_items[] = { "EN", "中文" };
        int language = v->lang;
        if (cui_segmented(ui, "##language", language_items, 2, &language, .size = CUI_SIZE_SM)) {
            apply_language(v, language);
        }

        int mode = v->theme_mode;
        if (cui_theme_switcher(ui, &mode, true)) {
            v->theme_mode = mode;
            apply_theme(ui, v);
        }
    }
}

static const char *topo_label(void *user, int node) {
    usb_viewer *v = user;
    return (node >= 0 && node < v->topo_count) ? v->topo_name[node] : "";
}

static const char *desc_label(void *user, int node) {
    usb_viewer *v = user;
    return (node >= 0 && node < v->desc_count) ? v->desc_c0[node] : "";
}

static int topo_compare(void *user, int a, int b) {
    usb_viewer *v = user;
    const char *sa = "";
    const char *sb = "";
    switch (v->sort.column) {
    case 1: sa = v->topo_vidpid[a]; sb = v->topo_vidpid[b]; break;
    case 2: sa = v->topo_class[a]; sb = v->topo_class[b]; break;
    case 3: sa = v->topo_speed[a]; sb = v->topo_speed[b]; break;
    case 4: sa = v->topo_port[a]; sb = v->topo_port[b]; break;
    default: sa = v->topo_name[a]; sb = v->topo_name[b]; break;
    }
    int c = strcmp(sa, sb);
    if (c == 0) c = strcmp(v->topo_name[a], v->topo_name[b]);
    return v->sort.descending ? -c : c;
}

static void draw_topology(cui_ctx *ui, usb_viewer *v) {
    cui_grid_column cols[] = {
        { tr("Device", "设备"), 230, CUI_TEXT_LEFT, true, false, 0 },
        { "VID:PID", 90, CUI_TEXT_LEFT, true, false, 1 },
        { tr("Class", "类"), 110, CUI_TEXT_LEFT, true, false, 3 },
        { tr("Speed", "速率"), 90, CUI_TEXT_LEFT, true, false, 2 },
        { tr("Port", "端口"), 70, CUI_TEXT_LEFT, true, false, 4 },
    };

    if (v->topo_count == 0) {
        if (v->search[0]) cui_muted(ui, tr("No devices match the filter.", "没有符合筛选条件的设备。"));
        else cui_muted(ui, tr("No USB devices found.", "未找到 USB 设备。"));
        return;
    }

    if (v->topo_dirty) build_topology(v);
    apply_topology_selection(v);

    cui_tree_table_begin(ui, "topology", cols, 5, v->topo_nodes, v->topo_count,
                         .root = v->topo_root, .sort = &v->sort, .cursor = &v->topo_cursor,
                         .guides = true, .label = topo_label, .user = v);
    int node;
    while ((node = cui_tree_table_row(ui)) >= 0) {
        cui_tree_table_name(ui, v->topo_name[node], v->topo_icon[node]);
        cui_data_grid_cell_text(ui, v->topo_vidpid[node]);
        cui_data_grid_cell_text(ui, v->topo_class[node]);
        cui_data_grid_cell_text(ui, v->topo_speed[node]);
        cui_data_grid_cell_text(ui, v->topo_port[node]);
    }
    cui_tree_table_events ev = cui_tree_table_end(ui);

    if (ev.sort_changed) {
        v->topo_root = cui_tree_sort(v->topo_nodes, v->topo_count, v->topo_root,
                                     topo_compare, v);
    }
    if (ev.selection_changed || ev.activated >= 0) {
        int chosen = ev.activated >= 0 ? ev.activated : v->topo_cursor;
        if (chosen >= 0 && chosen < v->topo_count) {
            if (v->topo_key[chosen][0]) {
                select_device(v, v->topo_key[chosen]);
            } else {
                select_bus(v, v->topo_bus[chosen]);
            }
        }
    }
}

static void draw_left_pane(cui_ctx *ui, usb_viewer *v) {
    cui_column(ui, .width = CUI_PX(460), .height = CUI_FILL,
               .bg = CUI_COLOR_SURFACE_MUTED, .pad = 12, .gap = 10) {
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            int r = cui_search(ui, "filter", v->search, sizeof v->search,
                               .placeholder = tr("Name, VID:PID, class", "名称、VID:PID、类"),
                               .width = CUI_FILL);
            if (r & CUI_CHANGED) {
                v->topo_dirty = true;
                build_topology(v);
            }
            if (cui_icon_button(ui, CUI_ICON_REFRESH_CW,
                                .tooltip = tr("Rescan now", "立即重新扫描"),
                                .shortcut = "Ctrl R"))
                v->request_refresh = true;
        }

        if (!v->model.libusb_ok) {
            cui_alert(ui, tr("libusb could not start", "libusb 无法启动"),
                      .description = v->model.init_error, .tone = CUI_TONE_DANGER);
        } else if (v->model.snap.error[0]) {
            cui_alert(ui, tr("Enumeration failed", "枚举失败"),
                      .description = v->model.snap.error, .tone = CUI_TONE_DANGER);
        }
        draw_topology(ui, v);

        char summary[128];
        snprintf(summary, sizeof summary, tr("%d device%s - %d bus%s", "%d 个设备 - %d 条总线"),
                 v->model.snap.count, v->model.snap.count == 1 ? "" : "es",
                 v->model.snap.bus_count, v->model.snap.bus_count == 1 ? "" : "es");
        cui_muted(ui, summary);
    }
}

static void draw_device_header(cui_ctx *ui, usb_viewer *v, const uv_device *d) {
    const char *vendor = d->manufacturer[0] ? d->manufacturer :
                         (d->id_vendor[0] ? d->id_vendor :
                          (d->win.manufacturer[0] ? d->win.manufacturer : NULL));
    char subtitle[320];
    if (vendor && d->serial[0]) {
        snprintf(subtitle, sizeof subtitle, tr("%s - SN %s - %s", "%s - 序列号 %s - %s"),
                 vendor, d->serial, d->location);
    } else if (vendor) {
        snprintf(subtitle, sizeof subtitle, "%s - %s", vendor, d->location);
    } else if (d->serial[0]) {
        snprintf(subtitle, sizeof subtitle, tr("SN %s - %s", "序列号 %s - %s"),
                 d->serial, d->location);
    } else {
        snprintf(subtitle, sizeof subtitle, "%s", d->location);
    }

    cui_row(ui, .width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_CENTER) {
        cui_box(ui, .width = CUI_PX(44), .height = CUI_PX(44), .radius = 10,
                .bg = CUI_COLOR_ACCENT_SUBTLE, .dir = CUI_STACK,
                .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
            cui_icon(ui, class_icon(d->class_code), 22, CUI_COLOR_ACCENT);
        }
        cui_column(ui, .gap = 2, .width = CUI_FILL) {
            cui_heading(ui, d->label, 4);
            cui_secondary(ui, subtitle);
        }
        cui_copy_button(ui, "copy-device-json", v->json);
    }

    char ids[24];
    snprintf(ids, sizeof ids, "%04x:%04x", d->vid, d->pid);
    cui_row(ui, .gap = 6, .wrap = true, .align = CUI_ALIGN_CENTER) {
        cui_badge(ui, ids, .tone = CUI_TONE_INFO, .size = CUI_SIZE_SM);
        cui_badge(ui, uv_speed_short(d->speed), .tone = speed_tone(d->speed), .size = CUI_SIZE_SM);
        cui_badge(ui, uv_class_short(d->class_code), .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
        char cfg[32];
        snprintf(cfg, sizeof cfg, tr("%u config%s", "%u 个配置"), (unsigned)d->num_configs,
                 d->num_configs == 1 ? "" : "s");
        cui_badge(ui, cfg, .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
        if (d->opened)
            cui_badge(ui, tr("device access", "设备可访问"),
                      .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
        else
            cui_badge(ui, tr("no device handle", "无设备句柄"),
                      .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
    }
}

static void draw_device_overview(cui_ctx *ui, usb_viewer *v, const uv_device *d) {
    char bcd_usb[16], bcd_dev[16], b1[160], b2[256], port[24], port_dash[24], speed[32];
    uv_format_bcd(d->usb_version, bcd_usb, sizeof bcd_usb);
    uv_format_bcd(d->device_version, bcd_dev, sizeof bcd_dev);
    format_port_path(d, port, sizeof port);
    format_port_path_dash(d, port_dash, sizeof port_dash);
    speed_text(d->speed, speed, sizeof speed);

    const char *vendor_name = d->manufacturer[0] ? d->manufacturer :
                              (d->id_vendor[0] ? d->id_vendor :
                               (d->win.manufacturer[0] ? d->win.manufacturer : "-"));
    const char *product_name = d->product[0] ? d->product :
                               (d->id_product[0] ? d->id_product :
                                (d->win.bus_reported[0] ? d->win.bus_reported :
                                 (d->win.description[0] ? d->win.description : "-")));
    const char *driver_name = d->win.service[0] ? d->win.service :
                              (d->win.driver[0] ? d->win.driver : "-");

    int total_interfaces = 0;
    int total_endpoints = 0;
    for (int c = 0; c < d->config_count; c++) {
        total_interfaces += d->configs[c].interface_count;
        for (int u = 0; u < d->configs[c].interface_count; u++)
            total_endpoints += d->configs[c].interfaces[u].endpoint_total;
    }

    cui_scroll(ui, .id = "dev-overview", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true) {
        cui_box(ui, .dir = CUI_GRID, .columns = 2, .min_column_width = 300, .gap = 14,
                .align = CUI_ALIGN_START) {
            cui_card(ui, .gap = 12) {
                cui_label(ui, tr("Device descriptor", "设备描述符"));
                cui_box(ui, .dir = CUI_GRID, .columns = 2, .min_column_width = 110, .gap = 10) {
                    fieldf(ui, tr("USB version", "USB 版本"), "%s", bcd_usb);
                    fieldf(ui, tr("Device version", "设备版本"), "%s", bcd_dev);
                    fieldf(ui, tr("Class", "类"), "%s (0x%02x)", uv_class_name(d->class_code),
                           (unsigned)d->class_code);
                    fieldf(ui, tr("Subclass / protocol", "子类 / 协议"), "0x%02x / 0x%02x",
                           (unsigned)d->subclass, (unsigned)d->protocol);
                    fieldf(ui, tr("Vendor ID", "厂商 ID"), "0x%04x", d->vid);
                    fieldf(ui, tr("Product ID", "产品 ID"), "0x%04x", d->pid);
                    field(ui, tr("Manufacturer", "制造商"), vendor_name);
                    field(ui, tr("Product", "产品"), product_name);
                    field(ui, tr("Serial number", "序列号"), d->serial[0] ? d->serial : "-");
                    fieldf(ui, tr("Max packet size", "最大包大小"), tr("%u bytes", "%u 字节"),
                           (unsigned)d->max_packet0);
                    fieldf(ui, tr("Configurations", "配置数"), "%u", (unsigned)d->num_configs);
                    fieldf(ui, tr("String indexes", "字符串索引"), "%u, %u, %u",
                           (unsigned)d->i_manufacturer, (unsigned)d->i_product, (unsigned)d->i_serial);
                    fieldf(ui, tr("Bus", "总线"), "%03u", (unsigned)d->bus);
                    fieldf(ui, tr("Address", "地址"), "%03u", (unsigned)d->address);
                    field(ui, tr("Port path", "端口路径"), port_dash);
                    field(ui, tr("Advertised speed", "协商速率"), speed);
                }
            }
            cui_card(ui, .gap = 12) {
                cui_label(ui, tr("Extra device data", "额外设备数据"));
                cui_box(ui, .dir = CUI_GRID, .columns = 2, .min_column_width = 110, .gap = 10) {
                    field(ui, tr("Vendor name", "厂商名称"), vendor_name);
                    field(ui, tr("Product name", "产品名称"), product_name);
                    field(ui, tr("USB ID vendor", "USB ID 厂商"), d->id_vendor[0] ? d->id_vendor : "-");
                    field(ui, tr("USB ID product", "USB ID 产品"), d->id_product[0] ? d->id_product : "-");
                    field(ui, tr("Driver", "驱动"), driver_name);
                    field(ui, tr("Container ID", "容器 ID"),
                          d->win.container_id[0] ? d->win.container_id : "-");
                    fieldf(ui, tr("USB bus / address", "USB 总线 / 地址"), "%u / %u",
                           (unsigned)d->bus, (unsigned)d->address);
                    fieldf(ui, tr("Insertions / removals", "插入 / 移除"), "%d / %d",
                           d->insertions, d->removals);
                    if (d->parent >= 0 && d->parent < v->model.snap.count) {
                        field(ui, tr("Parent device", "父设备"),
                              v->model.snap.devices[d->parent].label);
                    } else {
                        field(ui, tr("Parent device", "父设备"), tr("Bus root", "总线根"));
                    }
                    fieldf(ui, tr("Port number / depth", "端口号 / 深度"), "%u / %d",
                           (unsigned)d->port_number, d->depth);
                }
                cui_box(ui, .dir = CUI_GRID, .columns = 1, .gap = 8) {
                    field(ui, tr("System path", "系统路径"),
                          d->win.instance_id[0] ? d->win.instance_id : "-");
                    field(ui, tr("Windows friendly name", "Windows 友好名称"),
                          d->win.friendly[0] ? d->win.friendly : "-");
                    field(ui, tr("Windows description", "Windows 描述"),
                          d->win.description[0] ? d->win.description : "-");
                    field(ui, tr("Bus reported name", "总线报告名称"),
                          d->win.bus_reported[0] ? d->win.bus_reported : "-");
                    field(ui, tr("Location info", "位置信息"),
                          d->win.location_info[0] ? d->win.location_info : "-");
                    field(ui, tr("Location path", "位置路径"),
                          d->win.location_path[0] ? d->win.location_path : "-");
                    field(ui, tr("Parent instance", "父实例"),
                          d->win.parent[0] ? d->win.parent : "-");
                }
                if (!d->win.instance_id[0]) {
                    cui_muted(ui, tr("Windows system properties are not available for this device.",
                                     "此设备没有可用的 Windows 系统属性。"));
                }
            }
            cui_card(ui, .gap = 12) {
                cui_label(ui, tr("Descriptor access", "描述符访问"));
                cui_box(ui, .dir = CUI_GRID, .columns = 2, .min_column_width = 110, .gap = 10) {
                    field(ui, tr("Device handle", "设备句柄"),
                          d->opened ? tr("opened", "已打开") : tr("not opened", "未打开"));
                    field(ui, tr("Strings", "字符串"),
                          d->opened ? tr("readable", "可读") : descriptor_note(d->string_error, false));
                    field(ui, tr("Configurations", "配置"),
                          d->config_ok ? tr("readable", "可读") : tr("unavailable", "不可用"));
                    field(ui, "BOS", d->bos_ok ? tr("readable", "可读") :
                                               descriptor_note(d->bos_error, d->opened));
                    field(ui, tr("Qualifier", "限定符"),
                          d->qualifier_ok ? tr("readable", "可读") :
                                            descriptor_note(d->qualifier_error, d->opened));
                    if (d->class_code == 0x09)
                        field(ui, tr("Hub descriptor", "集线器描述符"),
                              d->hub_ok ? tr("readable", "可读") :
                                          descriptor_note(d->hub_error, d->opened));
                    fieldf(ui, tr("Interfaces / endpoints", "接口 / 端点"), "%d / %d",
                           total_interfaces, total_endpoints);
                }
                if (!d->opened) {
                    snprintf(b1, sizeof b1, "%s", libusb_error_name(d->string_error));
                    cui_alert(ui, tr("Strings need device access", "读取字符串需要设备访问权限"),
                              .description = b1, .tone = CUI_TONE_WARNING);
                }
                if (!d->config_ok) {
                    cui_alert(ui, tr("Configuration descriptors unavailable", "配置描述符不可用"),
                              .description = d->config_error_text, .tone = CUI_TONE_WARNING);
                }
            }
            cui_card(ui, .gap = 10) {
                cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_label(ui, tr("Descriptor summary", "描述符摘要"));
                    cui_spacer(ui);
                    char hex[128];
                    hex_line(d->raw_desc, (int)sizeof d->raw_desc, hex, sizeof hex, 18);
                    cui_copy_button(ui, "copy-device-hex", hex);
                }
                snprintf(b1, sizeof b1, tr("%d configuration(s), %d interface(s), %d endpoint(s)",
                                           "%d 个配置，%d 个接口，%d 个端点"),
                         d->config_count, total_interfaces, total_endpoints);
                cui_text(ui, b1);
                for (int c = 0; c < d->config_count; c++) {
                    const uv_config *cfg = &d->configs[c];
                    int endpoints = 0;
                    for (int u = 0; u < cfg->interface_count; u++)
                        endpoints += cfg->interfaces[u].endpoint_total;
                    snprintf(b2, sizeof b2, tr("Configuration %u - %d interface(s) - %d endpoint(s) - %u mA%s%s",
                                               "配置 %u - %d 个接口 - %d 个端点 - %u mA%s%s"),
                             (unsigned)cfg->value, cfg->num_interfaces, endpoints,
                             (unsigned)cfg->max_power * 2,
                             cfg->name[0] ? " - " : "", cfg->name);
                    cui_muted(ui, b2);
                }
            }
        }
    }
}

static void draw_device_descriptors(cui_ctx *ui, usb_viewer *v) {
    cui_grid_column cols[] = {
        { tr("Descriptor", "描述符"), 230, CUI_TEXT_LEFT, false, false, 0 },
        { tr("Context", "上下文"), 200, CUI_TEXT_LEFT, false, false, 1 },
        { tr("Details", "详情"), 300, CUI_TEXT_LEFT, false, false, 2 },
    };

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_label(ui, tr("Descriptor tree", "描述符树"));
        cui_badge(ui, tr("expand with the chevrons", "点击箭头展开"),
                  .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);
        cui_spacer(ui);
        if (cui_button(ui, tr("Rebuild", "重建"), .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW))
            v->request_refresh = true;
    }

    if (v->desc_count == 0) {
        cui_empty_state(ui, tr("No descriptors", "无描述符"), .icon = CUI_ICON_LAYERS,
                        .description = tr("This device did not expose configuration descriptors to libusb.",
                                          "此设备没有向 libusb 提供配置描述符。"));
        return;
    }

    cui_tree_table_begin(ui, "descriptors", cols, 3, v->desc_nodes, v->desc_count,
                         .root = v->desc_root, .height = CUI_FILL, .guides = true,
                         .label = desc_label, .user = v);
    int node;
    while ((node = cui_tree_table_row(ui)) >= 0) {
        cui_tree_table_name(ui, v->desc_c0[node], v->desc_icon[node]);
        cui_data_grid_cell_text(ui, v->desc_c1[node]);
        cui_data_grid_cell_text(ui, v->desc_c2[node]);
    }
    cui_tree_table_end(ui);
}

static void draw_device_raw(cui_ctx *ui, usb_viewer *v) {
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_label(ui, tr("JSON report", "JSON 报告"));
        cui_badge(ui, tr("formatted tree", "格式化树"), .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);
        cui_spacer(ui);
        cui_copy_button(ui, "copy-raw-json", v->json);
    }
    cui_scroll(ui, .id = "dev-json", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true) {
        char id[160];
        snprintf(id, sizeof id, "device-json-%s", v->selected_key);
        if (!cui_json_view(ui, id, v->json, .expand_depth = 2)) {
            cui_muted(ui, tr("The JSON tree shows where parsing stopped.",
                             "JSON 树显示了解析停止的位置。"));
        }
        cui_muted(ui, tr("Click an object or array row to fold or unfold it.",
                         "点击对象或数组行以折叠或展开。"));
    }
}

static void draw_history(cui_ctx *ui, usb_viewer *v) {
    cui_scroll(ui, .id = "history", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true) {
        cui_box(ui, .dir = CUI_GRID, .columns = 2, .min_column_width = 300, .gap = 14) {
            cui_card(ui, .gap = 10) {
                cui_label(ui, tr("Recent hotplug events", "最近热插拔事件"));
                if (v->model.event_count == 0) {
                    cui_muted(ui, tr("Connect or disconnect a device to see events here.",
                                     "连接或断开设备后，事件会显示在这里。"));
                } else {
                    int shown = v->model.event_count < 12 ? v->model.event_count : 12;
                    for (int i = 0; i < shown; i++) {
                        const uv_event *e = uv_model_event(&v->model, i);
                        if (!e) continue;
                        char when[16];
                        format_clock(e->when, when, sizeof when);
                        char desc[240];
                        snprintf(desc, sizeof desc, "%s - %s", e->label, e->location);
                        cui_timeline_item(ui, e->added ? tr("Connected", "已连接") :
                                                                            tr("Disconnected", "已断开"),
                                          .time = when, .description = desc,
                                          .icon = e->added ? CUI_ICON_PLUS : CUI_ICON_MINUS,
                                          .tone = e->added ? CUI_TONE_SUCCESS : CUI_TONE_DANGER,
                                          .last = i == shown - 1);
                    }
                }
            }
            cui_card(ui, .gap = 10) {
                cui_label(ui, tr("Persistence", "持久化"));
                cui_box(ui, .dir = CUI_GRID, .columns = 1, .gap = 8) {
                    fieldf(ui, tr("Tracked devices", "跟踪的设备"), "%d / %d",
                           v->model.tracked_count, UV_MAX_TRACKED);
                    fieldf(ui, tr("Session events", "会话事件"), "%d", v->model.event_count);
                    field(ui, tr("History file", "历史文件"), v->model.history_path);
                    field(ui, tr("USB ID database", "USB ID 数据库"), uv_usb_ids_source());
                }
                cui_muted(ui, tr("Drop usb.ids next to the executable (or in %APPDATA%\\usb-viewr) for the full USB ID database.",
                                 "将 usb.ids 放在可执行文件旁（或 %APPDATA%\\usb-viewr 目录）以使用完整 USB ID 数据库。"));
                cui_row(ui, .gap = 8, .wrap = true) {
                    cui_copy_button(ui, "copy-history-path", v->model.history_path);
                    if (cui_button(ui, tr("Clear history", "清除历史"), .variant = CUI_BUTTON_DANGER,
                                   .icon = CUI_ICON_TRASH_2, .size = CUI_SIZE_SM)) {
                        uv_model_clear_history(&v->model);
                        v->request_refresh = true;
                        cui_toast(ui, tr("Hotplug history cleared", "热插拔历史已清除"),
                                  .tone = CUI_TONE_SUCCESS);
                    }
                }
            }
        }

        cui_card(ui, .gap = 8) {
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_label(ui, tr("Tracked devices", "跟踪的设备"));
                cui_spacer(ui);
                cui_badge(ui, tr("insertions / removals", "插入 / 移除"),
                          .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);
            }
            if (v->model.tracked_count == 0) {
                cui_muted(ui, tr("Nothing tracked yet. The first scan fills this table.",
                                 "尚未跟踪任何设备。首次扫描会填充此表。"));
            } else {
                cui_table_column cols[] = {
                    { tr("Device", "设备"), CUI_FILL, CUI_TEXT_LEFT, false },
                    { tr("Location", "位置"), CUI_PX(130), CUI_TEXT_LEFT, false },
                    { tr("In", "插入"), CUI_PX(50), CUI_TEXT_RIGHT, false },
                    { tr("Out", "移除"), CUI_PX(50), CUI_TEXT_RIGHT, false },
                    { tr("Last seen", "最后出现"), CUI_PX(140), CUI_TEXT_LEFT, false },
                    { tr("Now", "当前"), CUI_PX(80), CUI_TEXT_LEFT, false },
                };
                cui_table(ui, "tracked", cols, 6, .height = CUI_PX(280), .striped = true) {
                    for (int i = 0; i < v->model.tracked_count; i++) {
                        const uv_tracked *t = &v->model.tracked[i];
                        cui_table_row(ui, false);
                        cui_table_cell(ui);
                        cui_text(ui, t->label, .nowrap = true);
                        cui_table_cell(ui);
                        cui_text(ui, t->location, .nowrap = true);
                        cui_table_cell_textf(ui, "%d", t->insertions);
                        cui_table_cell_textf(ui, "%d", t->removals);
                        cui_table_cell(ui);
                        char seen[32];
                        uv_model_format_last_seen(t->last_seen, seen, sizeof seen);
                        cui_text(ui, seen, .nowrap = true);
                        cui_table_cell(ui);
                        cui_badge(ui, t->present ? tr("present", "在线") : tr("gone", "离线"),
                                  .tone = t->present ? CUI_TONE_SUCCESS : CUI_TONE_NEUTRAL,
                                  .dot = true, .size = CUI_SIZE_SM);
                    }
                }
            }
        }

        cui_card(ui, .gap = 8) {
            if (cui_accordion_begin(ui, tr("Session log", "会话日志"), &v->show_logs)) {
                cui_code_block(ui, "session-log", v->model.logs, .lang = "text",
                               .title = "usb-viewr.log", .max_height = 220, .size = 12);
                cui_accordion_end(ui);
            }
        }
    }
}

static void draw_device_details(cui_ctx *ui, usb_viewer *v, const uv_device *d) {
    draw_device_header(ui, v, d);

    const char *tab_items[] = { tr("Overview", "概览"), tr("Descriptors", "描述符"), "JSON",
                                tr("History", "历史") };
    static const char *const tab_icons[] = { CUI_ICON_INFO, CUI_ICON_LAYERS, CUI_ICON_CODE, CUI_ICON_HISTORY };
    cui_tabs(ui, "device-tabs", tab_items, 4, &v->tab, .icons = tab_icons);

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL) {
        if (v->tab == 0) draw_device_overview(ui, v, d);
        else if (v->tab == 1) draw_device_descriptors(ui, v);
        else if (v->tab == 2) draw_device_raw(ui, v);
        else draw_history(ui, v);
    }
}

static void draw_bus_details(cui_ctx *ui, usb_viewer *v) {
    int onboard = 0;
    int opened = 0;
    for (int i = 0; i < v->model.snap.count; i++) {
        const uv_device *d = &v->model.snap.devices[i];
        if (d->bus != v->selected_bus) continue;
        onboard++;
        if (d->opened) opened++;
    }

    char title[32];
    snprintf(title, sizeof title, tr("Bus %03u", "总线 %03u"), (unsigned)v->selected_bus);

    cui_row(ui, .width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_CENTER) {
        cui_box(ui, .width = CUI_PX(44), .height = CUI_PX(44), .radius = 10,
                .bg = CUI_COLOR_ACCENT_SUBTLE, .dir = CUI_STACK,
                .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
            cui_icon(ui, CUI_ICON_SERVER, 22, CUI_COLOR_ACCENT);
        }
        cui_column(ui, .gap = 2, .width = CUI_FILL) {
            cui_heading(ui, title, 4);
            cui_secondary(ui, tr("USB bus - the devices on this bus are listed below.",
                                 "USB 总线 - 此总线上的设备如下。"));
        }
        cui_copy_button(ui, "copy-bus-json", v->json);
    }
    cui_row(ui, .gap = 6, .wrap = true) {
        char b[48];
        snprintf(b, sizeof b, tr("%d device%s", "%d 个设备"), onboard,
                 onboard == 1 ? "" : "s");
        cui_badge(ui, b, .tone = CUI_TONE_INFO, .size = CUI_SIZE_SM);
        snprintf(b, sizeof b, tr("%d opened by libusb", "%d 个已由 libusb 打开"), opened);
        cui_badge(ui, b, .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
    }

    cui_scroll(ui, .id = "bus-details", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true) {
        cui_box(ui, .dir = CUI_GRID, .columns = 2, .min_column_width = 300, .gap = 14) {
            cui_card(ui, .gap = 10) {
                cui_label(ui, tr("Bus summary", "总线摘要"));
                cui_box(ui, .dir = CUI_GRID, .columns = 1, .gap = 8) {
                    fieldf(ui, tr("Bus number", "总线号"), "%u", (unsigned)v->selected_bus);
                    fieldf(ui, tr("Devices", "设备数"), "%d", onboard);
                    fieldf(ui, tr("Opened for strings/BOS", "为字符串/BOS 打开"), "%d", opened);
                    fieldf(ui, tr("Total buses", "总线总数"), "%d", v->model.snap.bus_count);
                    fieldf(ui, tr("Last scan", "上次扫描"),
                           tr("%d device(s) enumerated", "%d 个设备已枚举"),
                           v->model.snap.count);
                }
            }
            cui_card(ui, .gap = 6) {
                cui_label(ui, tr("Devices on this bus", "此总线上的设备"));
                if (onboard == 0) cui_muted(ui, tr("No devices on this bus.",
                                                   "此总线上没有设备。"));
                for (int i = 0; i < v->model.snap.count; i++) {
                    const uv_device *d = &v->model.snap.devices[i];
                    if (d->bus != v->selected_bus) continue;
                    cui_push_id_int(ui, i);
                    char sub[200];
                    snprintf(sub, sizeof sub, "%04x:%04x - %s - %s",
                             d->vid, d->pid, uv_class_short(d->class_code), d->location);
                    if (cui_list_item(ui, d->label, .icon = class_icon(d->class_code),
                                      .subtitle = sub, .trailing = uv_speed_short(d->speed),
                                      .selected = i == v->selected_index)) {
                        select_device(v, d->key);
                    }
                    cui_pop_id(ui);
                }
            }
        }
    }
}

static void draw_right_pane(cui_ctx *ui, usb_viewer *v) {
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 16, .gap = 12) {
        if (v->selection == UV_SELECT_DEVICE) {
            const uv_device *d = uv_model_find_device(&v->model, v->selected_key);
            if (d && strcmp(v->desc_key, d->key) != 0) build_descriptors(v);
            if (d) {
                draw_device_details(ui, v, d);
            } else {
                v->selection = UV_SELECT_NONE;
                v->selected_key[0] = 0;
            }
        } else if (v->selection == UV_SELECT_BUS) {
            draw_bus_details(ui, v);
        }

        if (v->selection == UV_SELECT_NONE) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .justify = CUI_JUSTIFY_CENTER, .align = CUI_ALIGN_CENTER) {
                if (cui_empty_state(ui, tr("No device selected", "未选择设备"),
                                    .icon = CUI_ICON_BOX,
                                    .description = tr("Pick a device in the tree, or rescan the USB bus.",
                                                      "请在左侧树中选择设备，或重新扫描 USB 总线。"),
                                    .action = tr("Rescan", "重新扫描"))) {
                    v->request_refresh = true;
                }
            }
        }
    }
}

static void draw_status(cui_ctx *ui, usb_viewer *v) {
    char left[160];
    snprintf(left, sizeof left,
             tr("%d device%s - %d bus%s - %d with limited descriptors",
                "%d 个设备 - %d 条总线 - %d 个描述符受限"),
             v->model.snap.count, v->model.snap.count == 1 ? "" : "es",
             v->model.snap.bus_count, v->model.snap.bus_count == 1 ? "" : "es",
             v->model.snap.config_error_count);

    cui_status_bar_begin(ui, "status", NULL);
    cui_status_bar_text(ui, left, .icon = CUI_ICON_BOX);
    if (v->model.snap.config_error_count > 0) {
        cui_status_bar_item(ui, tr("limited access", "访问受限"), .tone = CUI_TONE_WARNING,
                            .tooltip = tr("Some devices need a driver (WinUSB/libusbK) or elevated access for strings and BOS.",
                                          "部分设备需要驱动（WinUSB/libusbK）或管理员权限才能读取字符串和 BOS。"));
    }
    cui_status_bar_spacer(ui);
    if (v->auto_refresh)
        cui_status_bar_item(ui, tr("auto 2s", "自动 2 秒"), .tone = CUI_TONE_SUCCESS);
    char when[64];
    if (v->model.snap.scanned_at) {
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &v->model.snap.scanned_at);
#else
        localtime_r(&v->model.snap.scanned_at, &tmv);
#endif
        strftime(when, sizeof when, tr("scanned %H:%M:%S", "扫描于 %H:%M:%S"), &tmv);
    } else {
        snprintf(when, sizeof when, "%s", tr("not scanned", "未扫描"));
    }
    cui_status_bar_text(ui, when, .icon = CUI_ICON_REFRESH_CW);
    cui_status_bar_text(ui, uv_libusb_version(), .icon = CUI_ICON_INFO);
    cui_status_bar_end(ui);
}

/* ------------------------------------------------------------------------ */
/* frame and main                                                           */
/* ------------------------------------------------------------------------ */

static void frame(cui_ctx *ui, usb_viewer *v) {
    double now = cui_time(ui);

    static bool fonts_loaded = false;
    if (!fonts_loaded) {
        fonts_loaded = true;
        load_fallback_fonts(ui);
    }

    if (!v->initialized) {
        v->initialized = true;
        v->last_scan_ui = now;
        do_scan(v, true);
    } else if (v->request_refresh ||
               (v->auto_refresh && now - v->last_scan_ui >= UV_REFRESH_SECONDS)) {
        bool manual = v->request_refresh;
        v->request_refresh = false;
        v->last_scan_ui = now;
        do_scan(v, manual);
    }

    if (!cui_wants_keyboard(ui)) {
        if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_R) || cui_shortcut(ui, 0, CUI_KEY_F5)) {
            v->request_refresh = true;
        }
    }

    /* The app sleeps when nothing animates; wake it for the next hotplug poll. */
    if (v->auto_refresh) {
        double remaining = UV_REFRESH_SECONDS - (now - v->last_scan_ui);
        if (remaining < 0.05) remaining = 0.05;
        cui_request_wakeup(ui, (float)remaining);
    }

    if (v->topo_dirty) build_topology(v);

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = CUI_COLOR_BACKGROUND) {
        draw_header(ui, v);
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL) {
            draw_left_pane(ui, v);
            cui_separator(ui);
            draw_right_pane(ui, v);
        }
        draw_status(ui, v);
    }
}

int main(void) {
    memset(&g_viewer, 0, sizeof g_viewer);
    g_viewer.auto_refresh = true;
    g_viewer.theme_mode = 2;
    g_viewer.lang = detect_system_language();
    g_lang = g_viewer.lang;
    g_viewer.sort = (cui_table_sort){ 0, false };
    g_viewer.topo_cursor = -1;
    g_viewer.selected_bus = -1;
    g_viewer.selected_index = -1;
    g_viewer.tab = 0;

    uv_model_init(&g_viewer.model);

    cui_app *app = cui_app_create(&(cui_app_desc){
        .title = tr("USB View - CUI", "USB 视图 - CUI"),
        .width = 1280,
        .height = 840,
        .min_width = 980,
        .min_height = 620,
        .theme = CUI_THEME_LIGHT,
        .accent = CUI_ACCENT_BLUE,
        .follow_system_theme = true,
    });
    if (!app) {
        uv_model_shutdown(&g_viewer.model);
        return 1;
    }
    g_viewer.app = app;

    while (cui_app_frame(app)) frame(cui_app_ui(app), &g_viewer);

    uv_model_shutdown(&g_viewer.model);
    cui_app_destroy(app);
    return 0;
}
