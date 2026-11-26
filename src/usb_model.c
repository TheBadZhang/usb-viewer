/*
 * usb-viewr data model: libusb enumeration, hotplug counters, JSON reports.
 */
#include "usb_model.h"
#include "usb_ids.h"

#include <libusb.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <direct.h>
#else
#  include <sys/stat.h>
#  include <sys/types.h>
#endif

#define UV_MIN(a, b) ((a) < (b) ? (a) : (b))

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <initguid.h>
#  include <devguid.h>
#  include <devpkey.h>
#  include <setupapi.h>
#endif

/* ------------------------------------------------------------------------ */
/* Windows device properties                                                */
/* ------------------------------------------------------------------------ */

#ifdef _WIN32
#define UV_WIN_MAX 256

typedef struct uv_win_entry {
    uv_windows_info info;
    unsigned vid, pid;
    int port_last;
    bool has_vidpid;
    bool used;
} uv_win_entry;

static void uv_w2u(const wchar_t *w, char *out, size_t cap) {
    out[0] = 0;
    if (!w || !*w) return;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) <= 0) out[0] = 0;
}

static void uv_win_reg_str(HDEVINFO devs, SP_DEVINFO_DATA *info, DWORD prop,
                           char *out, size_t cap) {
    out[0] = 0;
    wchar_t buf[1024];
    DWORD type = 0, size = 0;
    if (SetupDiGetDeviceRegistryPropertyW(devs, info, prop, &type, (PBYTE)buf,
                                          (DWORD)sizeof buf, &size)) {
        uv_w2u(buf, out, cap);
    }
}

static void uv_win_dev_str(HDEVINFO devs, SP_DEVINFO_DATA *info, const DEVPROPKEY *key,
                           char *out, size_t cap) {
    out[0] = 0;
    wchar_t buf[2048];
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    if (SetupDiGetDevicePropertyW(devs, info, key, &type, (PBYTE)buf, (DWORD)sizeof buf,
                                  &size, 0) && type == DEVPROP_TYPE_STRING) {
        uv_w2u(buf, out, cap);
    }
}

static bool uv_win_dev_u32(HDEVINFO devs, SP_DEVINFO_DATA *info, const DEVPROPKEY *key,
                           uint32_t *out) {
    uint32_t value = 0;
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    if (!SetupDiGetDevicePropertyW(devs, info, key, &type, (PBYTE)&value,
                                   (DWORD)sizeof value, &size, 0)) return false;
    if (type != DEVPROP_TYPE_UINT32) return false;
    *out = value;
    return true;
}

static void uv_win_dev_guid(HDEVINFO devs, SP_DEVINFO_DATA *info, const DEVPROPKEY *key,
                            char *out, size_t cap) {
    GUID guid;
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    out[0] = 0;
    if (!SetupDiGetDevicePropertyW(devs, info, key, &type, (PBYTE)&guid,
                                   (DWORD)sizeof guid, &size, 0)) return;
    if (type != DEVPROP_TYPE_GUID) return;
    snprintf(out, cap, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             (unsigned long)guid.Data1, guid.Data2, guid.Data3,
             guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
             guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
}

/* "PCIROOT(0)#PCI(1D00)#USBROOT(0)#USB(1)#USB(2)" -> {1, 2}. */
static int uv_parse_usb_paths(const char *paths, uint8_t *out, int max) {
    int count = 0;
    const char *p = paths;
    while (p && *p && count < max) {
        p = strstr(p, "USB(");
        if (!p) break;
        p += 4;
        int value = 0;
        bool any = false;
        while (*p >= '0' && *p <= '9') {
            value = value * 10 + (*p - '0');
            p++;
            any = true;
        }
        if (any) out[count++] = (uint8_t)value;
        if (*p == ')') p++;
    }
    return count;
}

static int uv_parse_port_last(const char *location_info) {
    const char *p = strstr(location_info, "Port_#");
    return p ? atoi(p + 6) : -1;
}

static int uv_win_collect(uv_win_entry *entries, int cap) {
    HDEVINFO devs = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (devs == INVALID_HANDLE_VALUE) return 0;

    int count = 0;
    for (DWORD i = 0; count < cap; i++) {
        SP_DEVINFO_DATA info;
        memset(&info, 0, sizeof info);
        info.cbSize = sizeof info;
        if (!SetupDiEnumDeviceInfo(devs, i, &info)) break;

        wchar_t iid[512];
        if (!SetupDiGetDeviceInstanceIdW(devs, &info, iid, 512, NULL)) continue;

        uv_win_entry entry;
        memset(&entry, 0, sizeof entry);
        uv_w2u(iid, entry.info.instance_id, sizeof entry.info.instance_id);
        if (strncmp(entry.info.instance_id, "USB\\", 4) != 0) continue;   /* skip the PCI host controller */
        entry.port_last = -1;

        const char *vp = strstr(entry.info.instance_id, "VID_");
        const char *pp = strstr(entry.info.instance_id, "PID_");
        if (vp && pp) {
            unsigned vid = 0, pid = 0;
            sscanf(vp + 4, "%4x", &vid);
            sscanf(pp + 4, "%4x", &pid);
            entry.vid = vid;
            entry.pid = pid;
            entry.has_vidpid = true;
        }

        uv_win_reg_str(devs, &info, SPDRP_FRIENDLYNAME, entry.info.friendly, sizeof entry.info.friendly);
        uv_win_reg_str(devs, &info, SPDRP_DEVICEDESC, entry.info.description, sizeof entry.info.description);
        uv_win_reg_str(devs, &info, SPDRP_MFG, entry.info.manufacturer, sizeof entry.info.manufacturer);
        uv_win_reg_str(devs, &info, SPDRP_SERVICE, entry.info.service, sizeof entry.info.service);
        uv_win_reg_str(devs, &info, SPDRP_LOCATION_INFORMATION, entry.info.location_info,
                       sizeof entry.info.location_info);
        uv_win_dev_str(devs, &info, &DEVPKEY_Device_BusReportedDeviceDesc,
                       entry.info.bus_reported, sizeof entry.info.bus_reported);
        if (!entry.info.service[0])
            uv_win_dev_str(devs, &info, &DEVPKEY_Device_Service,
                           entry.info.service, sizeof entry.info.service);
        uv_win_dev_str(devs, &info, &DEVPKEY_Device_Driver,
                       entry.info.driver, sizeof entry.info.driver);
        uv_win_dev_str(devs, &info, &DEVPKEY_Device_LocationPaths,
                       entry.info.location_path, sizeof entry.info.location_path);
        uv_win_dev_str(devs, &info, &DEVPKEY_Device_Parent,
                       entry.info.parent, sizeof entry.info.parent);
        uv_win_dev_guid(devs, &info, &DEVPKEY_Device_ContainerId,
                        entry.info.container_id, sizeof entry.info.container_id);

        uint32_t value = 0;
        if (uv_win_dev_u32(devs, &info, &DEVPKEY_Device_BusNumber, &value)) {
            entry.info.bus = (uint8_t)value;
            entry.info.has_bus = true;
        }
        if (uv_win_dev_u32(devs, &info, &DEVPKEY_Device_Address, &value)) {
            entry.info.address = (uint8_t)value;
            entry.info.has_address = true;
        }

        uint8_t path[8];
        int n = uv_parse_usb_paths(entry.info.location_path, path, 8);
        if (n > 0) {
            size_t used = 0;
            entry.info.port_path[0] = 0;
            for (int k = 0; k < n && used + 3 < sizeof entry.info.port_path; k++) {
                used += (size_t)snprintf(entry.info.port_path + used,
                                         sizeof entry.info.port_path - used,
                                         k ? "-%u" : "%u", (unsigned)path[k]);
            }
            entry.port_last = path[n - 1];
        } else {
            entry.port_last = uv_parse_port_last(entry.info.location_info);
            if (entry.port_last >= 0) {
                snprintf(entry.info.port_path, sizeof entry.info.port_path, "%d", entry.port_last);
            }
        }
        entries[count++] = entry;
    }
    SetupDiDestroyDeviceInfoList(devs);
    return count;
}

static void uv_win_match(uv_device *d, uv_win_entry *entries, int count) {
    bool root_hub = d->class_code == 0x09 && d->address == 0 && d->parent < 0;
    char port[32];
    uv_format_port_path(d, port, sizeof port, '-');

    int best = -1;
    int best_score = 0;
    for (int i = 0; i < count; i++) {
        uv_win_entry *e = &entries[i];
        if (e->used) continue;
        int score = 0;
        if (root_hub) {
            if (strstr(e->info.instance_id, "ROOT_HUB")) {
                score = 80;
                if (d->speed >= LIBUSB_SPEED_SUPER && strstr(e->info.description, "3.0")) score += 10;
                if (d->speed < LIBUSB_SPEED_SUPER && strstr(e->info.description, "2.0")) score += 10;
            }
        } else if (e->has_vidpid && e->vid == d->vid && e->pid == d->pid) {
            if (e->info.port_path[0] && strcmp(e->info.port_path, port) == 0) score = 110;
            else if (e->port_last >= 0 && e->port_last == d->port_number) score = 100;
            else if (e->info.has_address && e->info.address == d->address) score = 70;
            else score = 20;
            if (d->product[0] && strcmp(d->product, e->info.bus_reported) == 0) score += 5;
        }
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best >= 0) {
        d->win = entries[best].info;
        entries[best].used = true;
    }
}
#endif /* _WIN32 */

/* ------------------------------------------------------------------------ */
/* small utilities                                                          */
/* ------------------------------------------------------------------------ */

static void uv_local_time(time_t t, struct tm *out) {
#ifdef _WIN32
    localtime_s(out, &t);
#else
    localtime_r(&t, out);
#endif
}

static void uv_sanitize(char *s) {
    for (; *s; ++s) {
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
    }
}

static void uv_mkdir_p(const char *dir) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", dir);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = 0;
#ifdef _WIN32
            _mkdir(tmp);
#else
            mkdir(tmp, 0755);
#endif
            *p = saved;
        }
    }
#ifdef _WIN32
    _mkdir(tmp);
#else
    mkdir(tmp, 0755);
#endif
}

static void uv_logf(uv_model *m, const char *fmt, ...) {
    char msg[360];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm tmv;
    uv_local_time(now, &tmv);
    char stamp[16];
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tmv);

    char line[420];
    snprintf(line, sizeof line, "[%s] %s\n", stamp, msg);

    size_t len = strlen(m->logs);
    size_t add = strlen(line);
    if (len + add >= UV_LOG_MAX) {
        size_t drop = len + add - UV_LOG_MAX + 1;
        if (drop > len) drop = len;
        memmove(m->logs, m->logs + drop, len - drop + 1);
        len -= drop;
    }
    if (add > UV_LOG_MAX - len - 1) add = UV_LOG_MAX - len - 1;
    memcpy(m->logs + len, line, add);
    m->logs[len + add] = 0;
}

static void uv_make_history_path(uv_model *m) {
#if defined(_WIN32)
    const char *base = getenv("APPDATA");
    if (!base || !*base) base = getenv("LOCALAPPDATA");
    if (!base || !*base) base = ".";
    char dir[400];
    snprintf(dir, sizeof dir, "%s\\usb-viewr", base);
    uv_mkdir_p(dir);
    snprintf(m->history_path, sizeof m->history_path, "%s\\history.tsv", dir);
#else
    const char *base = getenv("XDG_DATA_HOME");
    char dir[400];
    if (base && *base) {
        snprintf(dir, sizeof dir, "%s/usb-viewr", base);
    } else {
        const char *home = getenv("HOME");
        snprintf(dir, sizeof dir, "%s/.local/share/usb-viewr", home && *home ? home : ".");
    }
    uv_mkdir_p(dir);
    snprintf(m->history_path, sizeof m->history_path, "%s/history.tsv", dir);
#endif
}

/* ------------------------------------------------------------------------ */
/* hotplug history                                                          */
/* ------------------------------------------------------------------------ */

static int uv_tracked_find(uv_model *m, const char *key) {
    for (int i = 0; i < m->tracked_count; i++) {
        if (strcmp(m->tracked[i].key, key) == 0) return i;
    }
    return -1;
}

static void uv_event_push(uv_model *m, bool added, const char *label, const char *location, time_t when) {
    uv_event *e = &m->events[m->event_head];
    memset(e, 0, sizeof *e);
    e->when = (long long)when;
    e->added = added;
    snprintf(e->label, sizeof e->label, "%s", label ? label : "");
    snprintf(e->location, sizeof e->location, "%s", location ? location : "");
    uv_sanitize(e->label);
    uv_sanitize(e->location);
    m->event_head = (m->event_head + 1) % UV_MAX_EVENTS;
    if (m->event_count < UV_MAX_EVENTS) m->event_count++;
}

const uv_event *uv_model_event(const uv_model *m, int back) {
    if (back < 0 || back >= m->event_count) return NULL;
    int idx = (m->event_head - 1 - back) % UV_MAX_EVENTS;
    if (idx < 0) idx += UV_MAX_EVENTS;
    return &m->events[idx];
}

static void uv_history_load(uv_model *m) {
    FILE *f = fopen(m->history_path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f) && m->tracked_count < UV_MAX_TRACKED) {
        char key[96], label[160], location[64];
        int ins = 0, rem = 0;
        long long last = 0;
        int n = sscanf(line, "%95[^\t]\t%159[^\t]\t%63[^\t]\t%d\t%d\t%lld",
                       key, label, location, &ins, &rem, &last);
        if (n < 4 || !key[0]) continue;
        uv_tracked *t = &m->tracked[m->tracked_count++];
        memset(t, 0, sizeof *t);
        snprintf(t->key, sizeof t->key, "%s", key);
        snprintf(t->label, sizeof t->label, "%s", label);
        snprintf(t->location, sizeof t->location, "%s", location);
        t->insertions = ins > 0 ? ins : 0;
        t->removals = rem > 0 ? rem : 0;
        t->last_seen = (n >= 6) ? last : 0;
        t->present = false;
    }
    fclose(f);
}

static void uv_history_save(uv_model *m) {
    if (!m->history_path[0]) return;
    FILE *f = fopen(m->history_path, "w");
    if (!f) {
        uv_logf(m, "could not write %s", m->history_path);
        return;
    }
    for (int i = 0; i < m->tracked_count; i++) {
        const uv_tracked *t = &m->tracked[i];
        fprintf(f, "%s\t%s\t%s\t%d\t%d\t%lld\n", t->key, t->label, t->location,
                t->insertions, t->removals, t->last_seen);
    }
    fclose(f);
}

void uv_model_clear_history(uv_model *m) {
    m->tracked_count = 0;
    m->event_count = 0;
    m->event_head = 0;
    m->first_scan = true;
    uv_history_save(m);
    uv_logf(m, "hotplug history cleared");
}

static void uv_history_after_scan(uv_model *m, time_t now) {
    bool seen[UV_MAX_TRACKED];
    memset(seen, 0, sizeof seen);
    bool changed = false;

    for (int i = 0; i < m->snap.count; i++) {
        uv_device *d = &m->snap.devices[i];
        int ti = uv_tracked_find(m, d->key);
        if (ti < 0) {
            if (m->tracked_count < UV_MAX_TRACKED) {
                ti = m->tracked_count++;
                uv_tracked *t = &m->tracked[ti];
                memset(t, 0, sizeof *t);
                snprintf(t->key, sizeof t->key, "%s", d->key);
                snprintf(t->label, sizeof t->label, "%s", d->label);
                snprintf(t->location, sizeof t->location, "%s", d->location);
                uv_sanitize(t->label);
                uv_sanitize(t->location);
                t->insertions = 1;
                t->present = true;
                t->last_seen = (long long)now;
                if (!m->first_scan) uv_event_push(m, true, d->label, d->location, now);
                changed = true;
            }
        } else {
            uv_tracked *t = &m->tracked[ti];
            if (!t->present) {
                if (!m->first_scan) {
                    t->insertions++;
                    uv_event_push(m, true, d->label, d->location, now);
                    changed = true;
                }
                t->present = true;
            }
            if (strcmp(t->label, d->label) != 0) {
                snprintf(t->label, sizeof t->label, "%s", d->label);
                uv_sanitize(t->label);
                changed = true;
            }
            if (strcmp(t->location, d->location) != 0) {
                snprintf(t->location, sizeof t->location, "%s", d->location);
                uv_sanitize(t->location);
                changed = true;
            }
            t->last_seen = (long long)now;
            seen[ti] = true;
        }
        if (ti >= 0) {
            d->insertions = m->tracked[ti].insertions;
            d->removals = m->tracked[ti].removals;
        }
    }

    for (int i = 0; i < m->tracked_count; i++) {
        uv_tracked *t = &m->tracked[i];
        if (t->present && !seen[i]) {
            t->present = false;
            if (!m->first_scan) {
                t->removals++;
                uv_event_push(m, false, t->label, t->location, now);
            }
            changed = true;
        }
    }

    if (m->first_scan) m->first_scan = false;
    if (changed) uv_history_save(m);
}

void uv_model_format_last_seen(long long when, char *out, size_t cap) {
    if (when <= 0) {
        snprintf(out, cap, "-");
        return;
    }
    time_t t = (time_t)when;
    struct tm tmv;
    uv_local_time(t, &tmv);
    strftime(out, cap, "%Y-%m-%d %H:%M", &tmv);
}

/* ------------------------------------------------------------------------ */
/* names                                                                    */
/* ------------------------------------------------------------------------ */

const char *uv_libusb_version(void) {
    return libusb_get_version()->rc ? libusb_get_version()->rc : "libusb";
}

const char *uv_speed_name(int speed) {
    switch (speed) {
    case LIBUSB_SPEED_LOW: return "Low speed (1.5 Mbps)";
    case LIBUSB_SPEED_FULL: return "Full speed (12 Mbps)";
    case LIBUSB_SPEED_HIGH: return "High speed (480 Mbps)";
    case LIBUSB_SPEED_SUPER: return "SuperSpeed (5 Gbps)";
    case LIBUSB_SPEED_SUPER_PLUS: return "SuperSpeed+ (10 Gbps)";
    default: return "Unknown";
    }
}

const char *uv_speed_short(int speed) {
    switch (speed) {
    case LIBUSB_SPEED_LOW: return "Low";
    case LIBUSB_SPEED_FULL: return "Full";
    case LIBUSB_SPEED_HIGH: return "High";
    case LIBUSB_SPEED_SUPER: return "SuperSpeed";
    case LIBUSB_SPEED_SUPER_PLUS: return "SuperSpeed+";
    default: return "Unknown";
    }
}

const char *uv_class_name(int cls) {
    switch (cls) {
    case 0x00: return "Per interface";
    case 0x01: return "Audio";
    case 0x02: return "Communications (CDC)";
    case 0x03: return "Human interface (HID)";
    case 0x05: return "Physical";
    case 0x06: return "Image";
    case 0x07: return "Printer";
    case 0x08: return "Mass storage";
    case 0x09: return "Hub";
    case 0x0a: return "CDC data";
    case 0x0b: return "Smart card";
    case 0x0d: return "Content security";
    case 0x0e: return "Video";
    case 0x0f: return "Personal healthcare";
    case 0x10: return "Audio/video";
    case 0x11: return "Billboard";
    case 0x12: return "USB-C bridge";
    case 0xdc: return "Diagnostic";
    case 0xe0: return "Wireless controller";
    case 0xef: return "Miscellaneous";
    case 0xfe: return "Application specific";
    case 0xff: return "Vendor specific";
    default: return "Unknown class";
    }
}

const char *uv_class_short(int cls) {
    switch (cls) {
    case 0x00: return "Interface";
    case 0x01: return "Audio";
    case 0x02: return "CDC";
    case 0x03: return "HID";
    case 0x06: return "Image";
    case 0x07: return "Printer";
    case 0x08: return "Storage";
    case 0x09: return "Hub";
    case 0x0e: return "Video";
    case 0xdc: return "Diagnostic";
    case 0xe0: return "Wireless";
    case 0xef: return "Misc";
    case 0xff: return "Vendor";
    default: return "Class";
    }
}

const char *uv_endpoint_type_name(int attributes) {
    switch (attributes & 0x03) {
    case 0: return "Control";
    case 1: return "Isochronous";
    case 2: return "Bulk";
    default: return "Interrupt";
    }
}

const char *uv_endpoint_dir_name(int address) {
    return (address & 0x80) ? "IN" : "OUT";
}

const char *uv_bos_cap_name(int type) {
    switch (type) {
    case 0x01: return "Wireless USB";
    case 0x02: return "USB 2.0 extension";
    case 0x03: return "SuperSpeed USB";
    case 0x04: return "Container ID";
    case 0x05: return "Platform";
    case 0x06: return "Power delivery";
    case 0x07: return "Battery info";
    case 0x08: return "PD consumer port";
    case 0x09: return "PD provider port";
    case 0x0a: return "SuperSpeedPlus";
    case 0x0b: return "Precision time measurement";
    case 0x0c: return "Wireless USB extension";
    case 0x0d: return "Billboard";
    case 0x0e: return "Authentication";
    case 0x0f: return "Billboarding";
    case 0x10: return "Configuration summary";
    case 0x11: return "Firmware update";
    default: return "Device capability";
    }
}

void uv_format_bcd(uint16_t bcd, char *out, size_t cap) {
    snprintf(out, cap, "%x.%02x", (unsigned)((bcd >> 8) & 0xff), (unsigned)(bcd & 0xff));
}

void uv_format_speed_mbps(int speed, char *out, size_t cap) {
    switch (speed) {
    case LIBUSB_SPEED_LOW: snprintf(out, cap, "1.5 Mb/s"); break;
    case LIBUSB_SPEED_FULL: snprintf(out, cap, "12.0 Mb/s"); break;
    case LIBUSB_SPEED_HIGH: snprintf(out, cap, "480.0 Mb/s"); break;
    case LIBUSB_SPEED_SUPER: snprintf(out, cap, "5000.0 Mb/s"); break;
    case LIBUSB_SPEED_SUPER_PLUS: snprintf(out, cap, "10000.0 Mb/s"); break;
    default: snprintf(out, cap, "-"); break;
    }
}

void uv_format_port_path(const uv_device *d, char *out, size_t cap, char separator) {
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < d->port_path_len && used + 3 < cap; i++) {
        used += (size_t)snprintf(out + used, cap - used, i ? "%c%u" : "%u",
                                 separator, (unsigned)d->port_path[i]);
    }
    if (!out[0]) snprintf(out, cap, "%u", (unsigned)d->address);
}

const char *uv_endpoint_sync_name(int attributes) {
    switch ((attributes >> 2) & 0x03) {
    case 0: return "no synchronization";
    case 1: return "asynchronous";
    case 2: return "adaptive";
    default: return "synchronous";
    }
}

const char *uv_endpoint_usage_name(int attributes) {
    switch ((attributes >> 4) & 0x03) {
    case 0: return "data";
    case 1: return "feedback";
    case 2: return "implicit feedback";
    default: return "reserved";
    }
}

/* ------------------------------------------------------------------------ */
/* descriptor copying                                                       */
/* ------------------------------------------------------------------------ */

static void uv_read_string(libusb_device_handle *h, int index, char *out, size_t cap) {
    out[0] = 0;
    if (!h || index <= 0) return;
    unsigned char buf[256];
    int n = libusb_get_string_descriptor_ascii(h, (uint8_t)index, buf, sizeof buf - 1);
    if (n <= 0) return;
    if ((size_t)n > cap - 1) n = (int)(cap - 1);
    memcpy(out, buf, (size_t)n);
    out[n] = 0;
    for (char *p = out; *p; ++p) {
        if ((unsigned char)*p < 0x20) *p = ' ';
    }
}

static void uv_copy_config(uv_device *d, const struct libusb_config_descriptor *cd,
                           libusb_context *ctx) {
    if (d->config_count >= UV_MAX_CONFIGS) return;
    uv_config *c = &d->configs[d->config_count++];
    memset(c, 0, sizeof *c);
    c->value = cd->bConfigurationValue;
    c->attributes = cd->bmAttributes;
    c->max_power = cd->MaxPower;
    c->num_interfaces = cd->bNumInterfaces;
    c->string_index = cd->iConfiguration;
    c->length = cd->bLength;
    c->descriptor_type = cd->bDescriptorType;
    c->total_length = cd->wTotalLength;
    c->extra_length = UV_MIN((int)cd->extra_length, (int)sizeof c->extra);
    if (c->extra_length > 0 && cd->extra)
        memcpy(c->extra, cd->extra, (size_t)c->extra_length);

    for (int i = 0; i < cd->bNumInterfaces && c->interface_count < UV_MAX_INTERFACES; i++) {
        const struct libusb_interface *itf = &cd->interface[i];
        for (int a = 0; a < itf->num_altsetting && c->interface_count < UV_MAX_INTERFACES; a++) {
            const struct libusb_interface_descriptor *id = &itf->altsetting[a];
            uv_interface *u = &c->interfaces[c->interface_count++];
            memset(u, 0, sizeof *u);
            u->number = id->bInterfaceNumber;
            u->alternate = id->bAlternateSetting;
            u->class_code = id->bInterfaceClass;
            u->subclass = id->bInterfaceSubClass;
            u->protocol = id->bInterfaceProtocol;
            u->string_index = id->iInterface;
            u->endpoint_total = id->bNumEndpoints;
            u->endpoint_count = (uint8_t)UV_MIN(id->bNumEndpoints, UV_MAX_ENDPOINTS);
            u->length = id->bLength;
            u->descriptor_type = id->bDescriptorType;
            u->extra_length = UV_MIN((int)id->extra_length, (int)sizeof u->extra);
            if (u->extra_length > 0 && id->extra)
                memcpy(u->extra, id->extra, (size_t)u->extra_length);

            for (int e = 0; e < u->endpoint_count; e++) {
                const struct libusb_endpoint_descriptor *ed = &id->endpoint[e];
                uv_endpoint *ep = &u->endpoints[e];
                ep->address = ed->bEndpointAddress;
                ep->attributes = ed->bmAttributes;
                ep->max_packet = ed->wMaxPacketSize;
                ep->max_packet_size = (uint16_t)(ed->wMaxPacketSize & 0x07ff);
                ep->additional_transactions = (uint8_t)((ed->wMaxPacketSize >> 11) & 0x03);
                ep->interval = ed->bInterval;
                ep->refresh = ed->bRefresh;
                ep->synch_address = ed->bSynchAddress;
                ep->length = ed->bLength;
                ep->descriptor_type = ed->bDescriptorType;
                ep->extra_length = UV_MIN((int)ed->extra_length, (int)sizeof ep->extra);
                if (ep->extra_length > 0 && ed->extra)
                    memcpy(ep->extra, ed->extra, (size_t)ep->extra_length);
                if (ctx) {
                    struct libusb_ss_endpoint_companion_descriptor *comp = NULL;
                    if (libusb_get_ss_endpoint_companion_descriptor(ctx, ed, &comp) == 0 && comp) {
                        ep->has_companion = true;
                        ep->companion_max_burst = comp->bMaxBurst;
                        ep->companion_attributes = comp->bmAttributes;
                        ep->companion_bytes_per_interval = comp->wBytesPerInterval;
                        libusb_free_ss_endpoint_companion_descriptor(comp);
                    }
                }
            }
        }
    }
}

static void uv_read_configs(uv_device *d, libusb_device *dev, libusb_context *ctx) {
    d->config_ok = false;
    d->config_count = 0;
    d->config_error = 0;
    d->config_error_text[0] = 0;

    int limit = UV_MIN((int)d->num_configs, UV_MAX_CONFIGS);
    for (int i = 0; i < limit; i++) {
        struct libusb_config_descriptor *cd = NULL;
        int r = libusb_get_config_descriptor(dev, (uint8_t)i, &cd);
        if (r == 0 && cd) {
            uv_copy_config(d, cd, ctx);
            libusb_free_config_descriptor(cd);
        } else if (!d->config_error) {
            d->config_error = r;
            snprintf(d->config_error_text, sizeof d->config_error_text, "%s",
                     libusb_error_name(r));
        }
    }
    d->config_ok = d->config_count > 0;
}

static void uv_read_bos(uv_device *d, libusb_device_handle *h) {
    struct libusb_bos_descriptor *bos = NULL;
    int r = libusb_get_bos_descriptor(h, &bos);
    d->bos_error = r;
    if (r != 0 || !bos) return;
    d->bos_ok = true;
    d->bos_total = bos->wTotalLength;
    d->bos_cap_count = UV_MIN((int)bos->bNumDeviceCaps, UV_BOS_CAPS);
    for (int i = 0; i < d->bos_cap_count; i++) {
        struct libusb_bos_dev_capability_descriptor *cap = bos->dev_capability[i];
        uv_bos_cap *bc = &d->bos_caps[i];
        memset(bc, 0, sizeof *bc);
        bc->type = cap->bDevCapabilityType;
        bc->length = cap->bLength;
        bc->byte_count = UV_MIN((int)cap->bLength, 32);
        memcpy(bc->bytes, cap, (size_t)bc->byte_count);
    }
    libusb_free_bos_descriptor(bos);
}

static void uv_read_qualifier_hub(uv_device *d, libusb_device_handle *h) {
    unsigned char buf[16];
    memset(buf, 0, sizeof buf);
    int r = libusb_get_descriptor(h, 0x06, 0, buf, 10);   /* DEVICE_QUALIFIER */
    d->qualifier_error = r;
    if (r >= 10) {
        d->qualifier_ok = true;
        memcpy(d->qualifier, buf, 10);
    }
    if (d->class_code == 0x09) {
        memset(buf, 0, sizeof buf);
        r = libusb_get_descriptor(h, 0x29, 0, buf, sizeof buf);   /* HUB */
        d->hub_error = r;
        if (r > 0) {
            d->hub_ok = true;
            d->hub_len = UV_MIN(r, (int)sizeof d->hub);
            memcpy(d->hub, buf, (size_t)d->hub_len);
        }
    }
}

static void uv_build_identity(uv_device *d) {
    char ports[32] = "";
    size_t used = 0;
    for (int i = 0; i < d->port_path_len && used + 3 < sizeof ports; i++) {
        used += (size_t)snprintf(ports + used, sizeof ports - used, i ? ".%u" : "%u",
                                 (unsigned)d->port_path[i]);
    }
    if (!ports[0]) snprintf(ports, sizeof ports, "a%u", (unsigned)d->address);

    if (d->serial[0]) {
        snprintf(d->key, sizeof d->key, "%04x:%04x:s:%s", d->vid, d->pid, d->serial);
    } else {
        snprintf(d->key, sizeof d->key, "%04x:%04x:b%u:%s", d->vid, d->pid, d->bus, ports);
    }
    uv_sanitize(d->key);

    if (d->id_product[0]) {
        snprintf(d->label, sizeof d->label, "%s", d->id_product);
    } else if (d->win.friendly[0]) {
        snprintf(d->label, sizeof d->label, "%s", d->win.friendly);
    } else if (d->win.bus_reported[0]) {
        snprintf(d->label, sizeof d->label, "%s", d->win.bus_reported);
    } else if (d->product[0]) {
        snprintf(d->label, sizeof d->label, "%s", d->product);
    } else if (d->win.description[0]) {
        snprintf(d->label, sizeof d->label, "%s", d->win.description);
    } else if (d->manufacturer[0]) {
        snprintf(d->label, sizeof d->label, "%s device", d->manufacturer);
    } else if (d->id_vendor[0]) {
        snprintf(d->label, sizeof d->label, "%s device", d->id_vendor);
    } else if (d->win.manufacturer[0]) {
        snprintf(d->label, sizeof d->label, "%s device", d->win.manufacturer);
    } else {
        snprintf(d->label, sizeof d->label, "USB device %04x:%04x", d->vid, d->pid);
    }

    if (d->port_path_len > 0) {
        snprintf(d->location, sizeof d->location, "Bus %u - Port %s", d->bus, ports);
    } else {
        snprintf(d->location, sizeof d->location, "Bus %u - Address %u", d->bus, d->address);
    }
}

static void uv_build_raw_descriptor(uv_device *d) {
    uint8_t *r = d->raw_desc;
    r[0] = 18;
    r[1] = 1;
    r[2] = (uint8_t)(d->usb_version & 0xff);
    r[3] = (uint8_t)(d->usb_version >> 8);
    r[4] = d->class_code;
    r[5] = d->subclass;
    r[6] = d->protocol;
    r[7] = d->max_packet0;
    r[8] = (uint8_t)(d->vid & 0xff);
    r[9] = (uint8_t)(d->vid >> 8);
    r[10] = (uint8_t)(d->pid & 0xff);
    r[11] = (uint8_t)(d->pid >> 8);
    r[12] = (uint8_t)(d->device_version & 0xff);
    r[13] = (uint8_t)(d->device_version >> 8);
    r[14] = 0;
    r[15] = 0;
    r[16] = 0;
    r[17] = d->num_configs;
}

/* ------------------------------------------------------------------------ */
/* enumeration                                                              */
/* ------------------------------------------------------------------------ */

bool uv_model_init(uv_model *m) {
    memset(m, 0, sizeof *m);
    m->first_scan = true;
    uv_make_history_path(m);
    uv_history_load(m);
    uv_usb_ids_init();
    uv_logf(m, "libusb %s", uv_libusb_version());
    uv_logf(m, "USB ID names: %s", uv_usb_ids_source());
    uv_logf(m, "history file: %s", m->history_path);

    libusb_context *ctx = NULL;
    int r = libusb_init(&ctx);
    if (r != 0) {
        m->libusb_ok = false;
        snprintf(m->init_error, sizeof m->init_error, "libusb_init failed: %s", libusb_error_name(r));
        uv_logf(m, "%s", m->init_error);
        return false;
    }
    m->ctx = ctx;
    m->libusb_ok = true;
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_NONE);
    uv_logf(m, "libusb initialized");
    return true;
}

void uv_model_shutdown(uv_model *m) {
    if (m->tracked_count > 0) uv_history_save(m);
    if (m->ctx) {
        libusb_exit((libusb_context *)m->ctx);
        m->ctx = NULL;
    }
    uv_usb_ids_shutdown();
}

void uv_model_scan(uv_model *m, double now_ui) {
    uv_snapshot *snap = &m->snap;
    memset(snap, 0, sizeof *snap);
    if (!m->libusb_ok || !m->ctx) {
        snprintf(snap->error, sizeof snap->error, "%s", m->init_error);
        return;
    }

    libusb_context *ctx = (libusb_context *)m->ctx;
    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    if (n < 0) {
        snprintf(snap->error, sizeof snap->error, "libusb_get_device_list: %s", libusb_error_name((int)n));
        uv_logf(m, "%s", snap->error);
        return;
    }

    libusb_device *ptrs[UV_MAX_DEVICES];
    memset(ptrs, 0, sizeof ptrs);

    for (ssize_t i = 0; i < n && snap->count < UV_MAX_DEVICES; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;

        uv_device *d = &snap->devices[snap->count];
        memset(d, 0, sizeof *d);
        d->parent = -1;
        d->bus = libusb_get_bus_number(list[i]);
        d->address = libusb_get_device_address(list[i]);
        d->port_number = libusb_get_port_number(list[i]);
        d->port_path_len = libusb_get_port_numbers(list[i], d->port_path, (int)sizeof d->port_path);
        if (d->port_path_len < 0) d->port_path_len = 0;
        d->speed = libusb_get_device_speed(list[i]);
        d->vid = dd.idVendor;
        d->pid = dd.idProduct;
        d->usb_version = dd.bcdUSB;
        d->device_version = dd.bcdDevice;
        d->class_code = dd.bDeviceClass;
        d->subclass = dd.bDeviceSubClass;
        d->protocol = dd.bDeviceProtocol;
        d->max_packet0 = dd.bMaxPacketSize0;
        d->num_configs = dd.bNumConfigurations;
        d->i_manufacturer = dd.iManufacturer;
        d->i_product = dd.iProduct;
        d->i_serial = dd.iSerialNumber;
        d->present = true;
        d->string_error = 0;

        uv_read_configs(d, list[i], ctx);
        if (!d->config_ok) snap->config_error_count++;

        libusb_device_handle *h = NULL;
        int open_error = libusb_open(list[i], &h);
        if (open_error == 0 && h) {
            d->opened = true;
            snap->opened_count++;
            uv_read_string(h, dd.iManufacturer, d->manufacturer, sizeof d->manufacturer);
            uv_read_string(h, dd.iProduct, d->product, sizeof d->product);
            uv_read_string(h, dd.iSerialNumber, d->serial, sizeof d->serial);
            for (int c = 0; c < d->config_count; c++) {
                uv_config *cfg = &d->configs[c];
                uv_read_string(h, cfg->string_index, cfg->name, sizeof cfg->name);
                for (int u = 0; u < cfg->interface_count; u++) {
                    uv_interface *itf = &cfg->interfaces[u];
                    uv_read_string(h, itf->string_index, itf->name, sizeof itf->name);
                }
            }
            uv_read_bos(d, h);
            uv_read_qualifier_hub(d, h);
            libusb_close(h);
        } else {
            d->string_error = open_error;
        }

        ptrs[snap->count] = list[i];
        snap->count++;
    }

    /* Parent links and depth, for the topology tree. */
    for (int i = 0; i < snap->count; i++) {
        libusb_device *p = libusb_get_parent(ptrs[i]);
        if (!p) continue;
        for (int j = 0; j < snap->count; j++) {
            if (ptrs[j] == p) {
                snap->devices[i].parent = j;
                break;
            }
        }
    }
    for (int i = 0; i < snap->count; i++) {
        int depth = 0;
        int p = snap->devices[i].parent;
        while (p >= 0 && depth < 16) {
            depth++;
            p = snap->devices[p].parent;
        }
        snap->devices[i].depth = depth;
    }

#ifdef _WIN32
    /* Windows system properties give names (and driver/instance data) for
     * devices libusb cannot open, such as vendor-driver-only devices. */
    static uv_win_entry win_entries[UV_WIN_MAX];
    int win_count = uv_win_collect(win_entries, UV_WIN_MAX);
#endif

    for (int i = 0; i < snap->count; i++) {
#ifdef _WIN32
        uv_win_match(&snap->devices[i], win_entries, win_count);
#endif
        const char *id_vendor = uv_usb_vendor_name(snap->devices[i].vid);
        const char *id_product = uv_usb_product_name(snap->devices[i].vid, snap->devices[i].pid);
        if (id_vendor) snprintf(snap->devices[i].id_vendor, sizeof snap->devices[i].id_vendor,
                                "%s", id_vendor);
        if (id_product) snprintf(snap->devices[i].id_product, sizeof snap->devices[i].id_product,
                                 "%s", id_product);
        uv_build_identity(&snap->devices[i]);
        uv_build_raw_descriptor(&snap->devices[i]);
    }

    bool bus_seen[256];
    memset(bus_seen, 0, sizeof bus_seen);
    for (int i = 0; i < snap->count; i++) {
        if (!bus_seen[snap->devices[i].bus]) {
            bus_seen[snap->devices[i].bus] = true;
            snap->bus_count++;
        }
    }

    time_t now = time(NULL);
    uv_history_after_scan(m, now);

    snap->scan_no = ++m->scans;
    snap->scanned_at = now;
    m->last_scan_ui = now_ui;

    if (snap->count != m->last_count || snap->config_error_count != m->last_errors) {
        uv_logf(m, "scan %lu: %d devices on %d bus(es), %d opened, %d without config descriptors",
                snap->scan_no, snap->count, snap->bus_count, snap->opened_count, snap->config_error_count);
        m->last_count = snap->count;
        m->last_errors = snap->config_error_count;
    }

    libusb_free_device_list(list, 1);
}

const uv_device *uv_model_find_device(const uv_model *m, const char *key) {
    if (!key || !*key) return NULL;
    for (int i = 0; i < m->snap.count; i++) {
        if (strcmp(m->snap.devices[i].key, key) == 0) return &m->snap.devices[i];
    }
    return NULL;
}

int uv_model_device_index(const uv_model *m, const char *key) {
    if (!key || !*key) return -1;
    for (int i = 0; i < m->snap.count; i++) {
        if (strcmp(m->snap.devices[i].key, key) == 0) return i;
    }
    return -1;
}

/* ------------------------------------------------------------------------ */
/* JSON report                                                              */
/* ------------------------------------------------------------------------ */

typedef struct uv_jb {
    char *buf;
    size_t cap;
    size_t len;
    bool truncated;
} uv_jb;

static void jb_raw(uv_jb *j, const char *s) {
    size_t n = strlen(s);
    if (j->len + n + 1 > j->cap) {
        n = j->cap > j->len + 1 ? j->cap - j->len - 1 : 0;
        j->truncated = true;
    }
    if (n > 0) {
        memcpy(j->buf + j->len, s, n);
        j->len += n;
    }
    j->buf[j->len] = 0;
}

static void jb_fmt(uv_jb *j, const char *fmt, ...) {
    if (j->len + 1 >= j->cap) {
        j->truncated = true;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->buf + j->len, j->cap - j->len, fmt, ap);
    va_end(ap);
    if (n < 0) {
        j->truncated = true;
        return;
    }
    if ((size_t)n >= j->cap - j->len) {
        j->len = j->cap - 1;
        j->buf[j->len] = 0;
        j->truncated = true;
    } else {
        j->len += (size_t)n;
    }
}

static void jb_str(uv_jb *j, const char *s) {
    jb_raw(j, "\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
            switch (*p) {
            case '"': jb_raw(j, "\\\""); break;
            case '\\': jb_raw(j, "\\\\"); break;
            case '\n': jb_raw(j, "\\n"); break;
            case '\r': jb_raw(j, "\\r"); break;
            case '\t': jb_raw(j, "\\t"); break;
            default:
                if (*p < 0x20) jb_fmt(j, "\\u%04x", (unsigned)*p);
                else {
                    char one[2] = { (char)*p, 0 };
                    jb_raw(j, one);
                }
                break;
            }
        }
    }
    jb_raw(j, "\"");
}

static void jb_hex(uv_jb *j, const uint8_t *p, int n) {
    jb_raw(j, "\"");
    for (int i = 0; i < n; i++) jb_fmt(j, "%02x", p[i]);
    jb_raw(j, "\"");
}

static void uv_iso_time(time_t t, char *out, size_t cap) {
    struct tm tmv;
    uv_local_time(t, &tmv);
    strftime(out, cap, "%Y-%m-%dT%H:%M:%S", &tmv);
}

static void jb_string_or_null(uv_jb *j, const char *s) {
    if (s && *s) jb_str(j, s);
    else jb_raw(j, "null");
}

static const char *uv_access_error(bool attempted, bool available, int err) {
    if (available) return "none";
    if (!attempted) return "device handle not available";
    return libusb_error_name(err);
}

void uv_build_json(const uv_model *m, const uv_device *d, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = 0;
    if (!d) return;

    uv_jb j = { buf, cap, 0, false };
    char iso[32];
    uv_iso_time(m->snap.scanned_at, iso, sizeof iso);

    jb_raw(&j, "{\n");
    jb_raw(&j, "  \"generator\": \"usb-viewr\",\n");
    jb_raw(&j, "  \"libusb\": ");
    jb_str(&j, uv_libusb_version());
    jb_raw(&j, ",\n  \"scanned_at\": ");
    jb_str(&j, iso);
    jb_fmt(&j, ",\n  \"device_count\": %d,\n", m->snap.count);

    jb_raw(&j, "  \"device\": {\n    \"key\": ");
    jb_str(&j, d->key);
    jb_raw(&j, ",\n    \"label\": ");
    jb_str(&j, d->label);
    jb_raw(&j, ",\n    \"location\": ");
    jb_str(&j, d->location);
    jb_fmt(&j, ",\n    \"bus\": %u,\n    \"address\": %u,\n    \"port_number\": %u,\n    \"port_path\": \"",
           (unsigned)d->bus, (unsigned)d->address, (unsigned)d->port_number);
    for (int i = 0; i < d->port_path_len; i++) {
        jb_fmt(&j, i ? ".%u" : "%u", (unsigned)d->port_path[i]);
    }
    jb_raw(&j, "\",\n    \"vid\": ");
    jb_fmt(&j, "\"%04x\",\n    \"pid\": \"%04x\",\n", d->vid, d->pid);
    jb_fmt(&j, "    \"usb_version\": \"%x.%02x\",\n    \"device_version\": \"%x.%02x\",\n",
           (unsigned)((d->usb_version >> 8) & 0xff), (unsigned)(d->usb_version & 0xff),
           (unsigned)((d->device_version >> 8) & 0xff), (unsigned)(d->device_version & 0xff));
    jb_fmt(&j, "    \"class\": { \"code\": %u, \"name\": ", (unsigned)d->class_code);
    jb_str(&j, uv_class_name(d->class_code));
    jb_fmt(&j, ", \"subclass\": %u, \"protocol\": %u },\n", (unsigned)d->subclass, (unsigned)d->protocol);
    jb_fmt(&j, "    \"max_packet_size_0\": %u,\n    \"num_configurations\": %u,\n",
           (unsigned)d->max_packet0, (unsigned)d->num_configs);
    jb_fmt(&j, "    \"speed\": { \"code\": %d, \"name\": ", d->speed);
    jb_str(&j, uv_speed_name(d->speed));
    jb_raw(&j, " },\n    \"strings\": { \"manufacturer\": ");
    jb_string_or_null(&j, d->manufacturer);
    jb_raw(&j, ", \"product\": ");
    jb_string_or_null(&j, d->product);
    jb_raw(&j, ", \"serial\": ");
    jb_string_or_null(&j, d->serial);
    jb_raw(&j, " },\n    \"string_indexes\": { ");
    jb_fmt(&j, "\"manufacturer\": %u, \"product\": %u, \"serial\": %u },\n",
           (unsigned)d->i_manufacturer, (unsigned)d->i_product, (unsigned)d->i_serial);
    jb_raw(&j, "    \"names\": { \"display\": ");
    jb_str(&j, d->label);
    jb_raw(&j, ", \"usb_manufacturer\": ");
    jb_string_or_null(&j, d->manufacturer);
    jb_raw(&j, ", \"usb_product\": ");
    jb_string_or_null(&j, d->product);
    jb_raw(&j, ", \"windows_friendly\": ");
    jb_string_or_null(&j, d->win.friendly);
    jb_raw(&j, ", \"windows_description\": ");
    jb_string_or_null(&j, d->win.description);
    jb_raw(&j, ", \"windows_bus_reported\": ");
    jb_string_or_null(&j, d->win.bus_reported);
    jb_raw(&j, ", \"usb_id_vendor\": ");
    jb_string_or_null(&j, d->id_vendor);
    jb_raw(&j, ", \"usb_id_product\": ");
    jb_string_or_null(&j, d->id_product);
    jb_raw(&j, " },\n");
    jb_raw(&j, "    \"windows\": { \"friendly\": ");
    jb_string_or_null(&j, d->win.friendly);
    jb_raw(&j, ", \"description\": ");
    jb_string_or_null(&j, d->win.description);
    jb_raw(&j, ", \"bus_reported\": ");
    jb_string_or_null(&j, d->win.bus_reported);
    jb_raw(&j, ", \"manufacturer\": ");
    jb_string_or_null(&j, d->win.manufacturer);
    jb_raw(&j, ", \"service\": ");
    jb_string_or_null(&j, d->win.service);
    jb_raw(&j, ", \"driver\": ");
    jb_string_or_null(&j, d->win.driver);
    jb_raw(&j, ", \"instance_id\": ");
    jb_string_or_null(&j, d->win.instance_id);
    jb_raw(&j, ", \"location_info\": ");
    jb_string_or_null(&j, d->win.location_info);
    jb_raw(&j, ", \"location_path\": ");
    jb_string_or_null(&j, d->win.location_path);
    jb_raw(&j, ", \"container_id\": ");
    jb_string_or_null(&j, d->win.container_id);
    jb_raw(&j, ", \"parent\": ");
    jb_string_or_null(&j, d->win.parent);
    jb_raw(&j, ", \"port_path\": ");
    jb_string_or_null(&j, d->win.port_path);
    jb_fmt(&j, ", \"bus\": %u, \"has_bus\": %s, \"address\": %u, \"has_address\": %s },\n",
           (unsigned)d->win.bus, d->win.has_bus ? "true" : "false",
           (unsigned)d->win.address, d->win.has_address ? "true" : "false");
    jb_raw(&j, "    \"usb_ids\": { \"vendor\": ");
    jb_string_or_null(&j, d->id_vendor);
    jb_raw(&j, ", \"product\": ");
    jb_string_or_null(&j, d->id_product);
    jb_raw(&j, " },\n");
    const char *extra_vendor = d->id_vendor[0] ? d->id_vendor :
                               (d->win.manufacturer[0] ? d->win.manufacturer : d->manufacturer);
    const char *extra_product = d->id_product[0] ? d->id_product :
                                (d->win.bus_reported[0] ? d->win.bus_reported : d->product);
    jb_raw(&j, "    \"extra\": { \"max_packet_size\": ");
    jb_fmt(&j, "%u, \"vendor\": ", (unsigned)d->max_packet0);
    jb_string_or_null(&j, extra_vendor);
    jb_raw(&j, ", \"product_name\": ");
    jb_string_or_null(&j, extra_product);
    jb_fmt(&j, ", \"string_indexes\": [%u, %u, %u] },\n",
           (unsigned)d->i_manufacturer, (unsigned)d->i_product, (unsigned)d->i_serial);
    jb_fmt(&j, "    \"access\": { \"opened\": %s, \"open_error\": %d, \"open_error_name\": ",
           d->opened ? "true" : "false", d->string_error);
    jb_str(&j, d->opened ? "none" : libusb_error_name(d->string_error));
    jb_fmt(&j, ", \"configuration_readable\": %s, \"bos_readable\": %s },\n",
           d->config_ok ? "true" : "false", d->bos_ok ? "true" : "false");

    jb_raw(&j, "    \"history\": { ");
    jb_fmt(&j, "\"insertions\": %d, \"removals\": %d, \"present\": %s },\n",
           d->insertions, d->removals, d->present ? "true" : "false");

    jb_raw(&j, "    \"raw_device_descriptor\": ");
    jb_hex(&j, d->raw_desc, (int)sizeof d->raw_desc);
    jb_raw(&j, ",\n    \"configurations\": [");

    for (int c = 0; c < d->config_count; c++) {
        const uv_config *cfg = &d->configs[c];
        jb_fmt(&j, "%s\n      { \"length\": %u, \"type\": %u, \"total_length\": %u, "
                   "\"value\": %u, \"attributes\": %u, \"self_powered\": %s, \"remote_wakeup\": %s, "
                   "\"max_power_ma\": %u, \"name\": ",
               c ? "," : "", (unsigned)cfg->length, (unsigned)cfg->descriptor_type,
               (unsigned)cfg->total_length, (unsigned)cfg->value, (unsigned)cfg->attributes,
               (cfg->attributes & 0x40) ? "true" : "false",
               (cfg->attributes & 0x20) ? "true" : "false", (unsigned)(cfg->max_power * 2));
        jb_string_or_null(&j, cfg->name);
        jb_raw(&j, ", \"extra\": ");
        jb_hex(&j, cfg->extra, cfg->extra_length);
        jb_fmt(&j, ", \"interface_count\": %d, \"interfaces\": [", cfg->num_interfaces);
        for (int u = 0; u < cfg->interface_count; u++) {
            const uv_interface *itf = &cfg->interfaces[u];
            jb_fmt(&j, "%s\n        { \"length\": %u, \"type\": %u, \"number\": %u, "
                       "\"alternate\": %u, \"class\": %u, \"class_name\": ",
                   u ? "," : "", (unsigned)itf->length, (unsigned)itf->descriptor_type,
                   (unsigned)itf->number, (unsigned)itf->alternate, (unsigned)itf->class_code);
            jb_str(&j, uv_class_name(itf->class_code));
            jb_fmt(&j, ", \"subclass\": %u, \"protocol\": %u, \"name\": ",
                   (unsigned)itf->subclass, (unsigned)itf->protocol);
            jb_string_or_null(&j, itf->name);
            jb_raw(&j, ", \"extra\": ");
            jb_hex(&j, itf->extra, itf->extra_length);
            jb_fmt(&j, ", \"endpoint_count\": %u, \"endpoints\": [", (unsigned)itf->endpoint_total);
            for (int e = 0; e < itf->endpoint_count; e++) {
                const uv_endpoint *ep = &itf->endpoints[e];
                jb_fmt(&j, "%s\n          { \"length\": %u, \"type\": %u, \"address\": \"0x%02x\", "
                           "\"endpoint_number\": %u, \"direction\": ",
                       e ? "," : "", (unsigned)ep->length, (unsigned)ep->descriptor_type,
                       (unsigned)ep->address, (unsigned)(ep->address & 0x0f));
                jb_str(&j, uv_endpoint_dir_name(ep->address));
                jb_raw(&j, ", \"transfer_type\": ");
                jb_str(&j, uv_endpoint_type_name(ep->attributes));
                jb_fmt(&j, ", \"attributes\": %u, \"sync\": ", (unsigned)ep->attributes);
                jb_str(&j, uv_endpoint_sync_name(ep->attributes));
                jb_raw(&j, ", \"usage\": ");
                jb_str(&j, uv_endpoint_usage_name(ep->attributes));
                jb_fmt(&j, ", \"max_packet_size\": %u, \"max_packet_raw\": %u, "
                           "\"additional_transactions\": %u, \"interval\": %u, \"refresh\": %u, "
                           "\"synch_address\": %u, \"extra\": ",
                       (unsigned)ep->max_packet_size, (unsigned)ep->max_packet,
                       (unsigned)ep->additional_transactions, (unsigned)ep->interval,
                       (unsigned)ep->refresh, (unsigned)ep->synch_address);
                jb_hex(&j, ep->extra, ep->extra_length);
                jb_fmt(&j, ", \"companion\": { \"present\": %s", ep->has_companion ? "true" : "false");
                if (ep->has_companion) {
                    jb_fmt(&j, ", \"max_burst\": %u, \"attributes\": %u, \"bytes_per_interval\": %u",
                           (unsigned)ep->companion_max_burst, (unsigned)ep->companion_attributes,
                           (unsigned)ep->companion_bytes_per_interval);
                }
                jb_raw(&j, " } }");
            }
            jb_raw(&j, " ] }");
        }
        jb_raw(&j, " ] }");
    }
    jb_raw(&j, "\n    ],\n");

    jb_fmt(&j, "    \"bos\": { \"available\": %s, \"attempted\": %s, \"error\": %d, \"error_name\": ",
           d->bos_ok ? "true" : "false", d->opened ? "true" : "false", d->bos_error);
    jb_str(&j, uv_access_error(d->opened, d->bos_ok, d->bos_error));
    jb_fmt(&j, ", \"total_length\": %u, \"capabilities\": [", (unsigned)d->bos_total);
    for (int i = 0; i < d->bos_cap_count; i++) {
        const uv_bos_cap *bc = &d->bos_caps[i];
        jb_fmt(&j, "%s\n      { \"type\": %u, \"name\": ", i ? "," : "", (unsigned)bc->type);
        jb_str(&j, uv_bos_cap_name(bc->type));
        jb_raw(&j, ", \"hex\": ");
        jb_hex(&j, bc->bytes, bc->byte_count);
        jb_raw(&j, " }");
    }
    jb_raw(&j, " ] },\n");

    jb_fmt(&j, "    \"qualifier\": { \"available\": %s, \"attempted\": %s, \"error\": %d, \"error_name\": ",
           d->qualifier_ok ? "true" : "false", d->opened ? "true" : "false", d->qualifier_error);
    jb_str(&j, uv_access_error(d->opened, d->qualifier_ok, d->qualifier_error));
    if (d->qualifier_ok) {
        jb_fmt(&j, ", \"usb_version\": \"%x.%02x\", \"class\": %u, \"subclass\": %u, \"protocol\": %u, "
                   "\"max_packet_size_0\": %u, \"num_configurations\": %u",
               (unsigned)((d->qualifier[2] | (d->qualifier[3] << 8)) >> 8),
               (unsigned)(d->qualifier[2] | (d->qualifier[3] << 8)) & 0xff,
               (unsigned)d->qualifier[4], (unsigned)d->qualifier[5], (unsigned)d->qualifier[6],
               (unsigned)d->qualifier[7], (unsigned)d->qualifier[8]);
    }
    jb_raw(&j, " },\n");

    jb_fmt(&j, "    \"hub\": { \"available\": %s, \"attempted\": %s, \"error\": %d, \"error_name\": ",
           d->hub_ok ? "true" : "false", d->opened ? "true" : "false", d->hub_error);
    jb_str(&j, uv_access_error(d->opened, d->hub_ok, d->hub_error));
    jb_raw(&j, ", \"hex\": ");
    jb_hex(&j, d->hub, d->hub_len);
    jb_raw(&j, " }\n  }\n}\n");
}

void uv_build_bus_json(const uv_model *m, int bus, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = 0;
    uv_jb j = { buf, cap, 0, false };
    char iso[32];
    uv_iso_time(m->snap.scanned_at, iso, sizeof iso);
    jb_raw(&j, "{\n  \"generator\": \"usb-viewr\",\n  \"kind\": \"bus\",\n  \"bus\": ");
    jb_fmt(&j, "%d,\n  \"scanned_at\": ", bus);
    jb_str(&j, iso);
    jb_raw(&j, ",\n  \"devices\": [");
    bool first = true;
    for (int i = 0; i < m->snap.count; i++) {
        const uv_device *d = &m->snap.devices[i];
        if (d->bus != bus) continue;
        jb_fmt(&j, "%s\n    { \"key\": ", first ? "" : ",");
        first = false;
        jb_str(&j, d->key);
        jb_raw(&j, ", \"label\": ");
        jb_str(&j, d->label);
        jb_fmt(&j, ", \"vid\": \"%04x\", \"pid\": \"%04x\", \"address\": %u }",
               d->vid, d->pid, (unsigned)d->address);
    }
    jb_raw(&j, "\n  ]\n}\n");
}
