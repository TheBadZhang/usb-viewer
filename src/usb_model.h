/*
 * usb-viewr data model.
 *
 * Enumerates USB devices with libusb, keeps a stable identity per device for
 * hotplug counters, and turns a device into a JSON report. No UI types and no
 * CUI dependency live here.
 */
#ifndef USB_MODEL_H
#define USB_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define UV_MAX_DEVICES 128
#define UV_MAX_CONFIGS 4
#define UV_MAX_INTERFACES 8
#define UV_MAX_ENDPOINTS 8
#define UV_MAX_STRING 128
#define UV_MAX_TRACKED 256
#define UV_MAX_EVENTS 100
#define UV_BOS_CAPS 8
#define UV_JSON_MAX 262144
#define UV_LOG_MAX 8192

typedef struct uv_endpoint {
    uint8_t address;
    uint8_t attributes;
    uint16_t max_packet;        /* raw wMaxPacketSize, including the multiplier bits */
    uint16_t max_packet_size;   /* bits 10:0 of wMaxPacketSize */
    uint8_t additional_transactions; /* bits 12:11 */
    uint8_t interval;
    uint8_t refresh;
    uint8_t synch_address;
    uint8_t length;
    uint8_t descriptor_type;
    bool has_companion;         /* SuperSpeed endpoint companion */
    uint8_t companion_max_burst;
    uint8_t companion_attributes;
    uint16_t companion_bytes_per_interval;
    int extra_length;
    uint8_t extra[32];
} uv_endpoint;

typedef struct uv_interface {
    uint8_t number;
    uint8_t alternate;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t protocol;
    uint8_t endpoint_total;     /* before clipping to UV_MAX_ENDPOINTS */
    uint8_t endpoint_count;
    int string_index;
    char name[UV_MAX_STRING];
    uint8_t length;
    uint8_t descriptor_type;
    int extra_length;
    uint8_t extra[48];
    uv_endpoint endpoints[UV_MAX_ENDPOINTS];
} uv_interface;

typedef struct uv_config {
    uint8_t value;
    uint8_t attributes;
    uint8_t max_power;          /* in 2 mA units, as the descriptor stores it */
    int num_interfaces;
    int string_index;
    char name[UV_MAX_STRING];
    int interface_count;
    uint8_t length;
    uint8_t descriptor_type;
    uint16_t total_length;
    int extra_length;
    uint8_t extra[64];
    uv_interface interfaces[UV_MAX_INTERFACES];
} uv_config;

typedef struct uv_windows_info {
    char friendly[160];
    char description[160];
    char bus_reported[160];
    char manufacturer[160];
    char service[128];
    char driver[128];
    char instance_id[256];
    char location_info[160];
    char location_path[256];
    char container_id[64];
    char parent[256];
    char port_path[32];
    uint8_t bus, address;
    bool has_bus, has_address;
} uv_windows_info;

typedef struct uv_bos_cap {
    uint8_t type;
    uint8_t length;
    int byte_count;
    uint8_t bytes[32];
} uv_bos_cap;

typedef struct uv_device {
    char key[96];               /* stable identity: VID:PID plus serial or port */
    char label[160];            /* product, or manufacturer, or VID:PID */
    char location[64];          /* "Bus 1 - Port 1.2" */

    uint8_t bus, address, port_number;
    uint8_t port_path[8];
    int port_path_len;
    uint16_t vid, pid, usb_version, device_version;
    uint8_t class_code, subclass, protocol, max_packet0, num_configs;
    uint8_t i_manufacturer, i_product, i_serial;
    int speed;
    int parent;                 /* index in the snapshot, or -1 */
    int depth;
    bool present;

    uv_windows_info win;        /* Windows system properties, empty elsewhere */

    bool opened;                /* libusb_open succeeded: strings/BOS readable */
    int string_error;

    bool config_ok;
    int config_count;
    int config_error;
    char config_error_text[96];
    char manufacturer[UV_MAX_STRING];
    char product[UV_MAX_STRING];
    char serial[UV_MAX_STRING];
    char id_vendor[160];        /* usb.ids vendor, when known */
    char id_product[160];       /* usb.ids product, when known */

    bool bos_ok;
    int bos_error;
    uint16_t bos_total;
    int bos_cap_count;
    uv_bos_cap bos_caps[UV_BOS_CAPS];

    bool qualifier_ok;
    int qualifier_error;
    uint8_t qualifier[10];

    bool hub_ok;
    int hub_error;
    uint8_t hub[16];
    int hub_len;

    uint8_t raw_desc[18];
    uv_config configs[UV_MAX_CONFIGS];

    int insertions;
    int removals;
} uv_device;

typedef struct uv_tracked {
    char key[96];
    char label[160];
    char location[64];
    int insertions;
    int removals;
    bool present;
    long long last_seen;        /* wall clock, seconds */
} uv_tracked;

typedef struct uv_event {
    long long when;
    bool added;
    char label[160];
    char location[64];
} uv_event;

typedef struct uv_snapshot {
    uv_device devices[UV_MAX_DEVICES];
    int count;
    int bus_count;
    int opened_count;
    int config_error_count;
    unsigned long scan_no;
    time_t scanned_at;
    char error[256];
} uv_snapshot;

typedef struct uv_model {
    void *ctx;                  /* libusb_context */
    bool libusb_ok;
    char init_error[256];

    uv_snapshot snap;

    uv_tracked tracked[UV_MAX_TRACKED];
    int tracked_count;
    uv_event events[UV_MAX_EVENTS];
    int event_count;
    int event_head;

    char history_path[512];
    char logs[UV_LOG_MAX];
    bool first_scan;
    unsigned long scans;
    double last_scan_ui;
    int last_count;
    int last_errors;
} uv_model;

bool uv_model_init(uv_model *m);
void uv_model_shutdown(uv_model *m);
/* Enumerates the bus, fills m->snap, updates hotplug counters and the log. */
void uv_model_scan(uv_model *m, double now_ui);

const uv_device *uv_model_find_device(const uv_model *m, const char *key);
int uv_model_device_index(const uv_model *m, const char *key);

/* A JSON report for one device (or one bus) written to buf, always NUL terminated. */
void uv_build_json(const uv_model *m, const uv_device *d, char *buf, size_t cap);
void uv_build_bus_json(const uv_model *m, int bus, char *buf, size_t cap);

void uv_model_clear_history(uv_model *m);
void uv_model_format_last_seen(long long when, char *out, size_t cap);

/* Newest event first: back = 0 is the latest. */
const uv_event *uv_model_event(const uv_model *m, int back);

const char *uv_libusb_version(void);
const char *uv_speed_name(int speed);
const char *uv_speed_short(int speed);
void uv_format_speed_mbps(int speed, char *out, size_t cap);
void uv_format_port_path(const uv_device *d, char *out, size_t cap, char separator);
const char *uv_class_name(int cls);
const char *uv_class_short(int cls);
const char *uv_endpoint_type_name(int attributes);
const char *uv_endpoint_dir_name(int address);
const char *uv_endpoint_sync_name(int attributes);
const char *uv_endpoint_usage_name(int attributes);
const char *uv_bos_cap_name(int type);
void uv_format_bcd(uint16_t bcd, char *out, size_t cap);

#endif
