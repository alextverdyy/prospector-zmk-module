/**
 * Prospector Scanner UI - Full Widget Test
 * NO CONTAINER PATTERN - All widgets use absolute positioning
 *
 * Screen: 280x240 (90 degree rotated from 240x280)
 *
 * Supports screen transitions via swipe gestures:
 * - Main Screen → DOWN → Display Settings
 * - Main Screen → RIGHT → Quick Actions (System Settings)
 * - Display Settings → UP → Main Screen
 * - Quick Actions → LEFT → Main Screen
 *
 * CRITICAL DESIGN PRINCIPLES (from CLAUDE.md):
 * 1. ISR/Callback から LVGL API を呼ばない - フラグを立てるだけ
 * 2. すべての処理は Main Task (LVGL timer) で実行
 * 3. コンテナを使用しない - すべて絶対座標で配置
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/retention/bootmode.h>  /* For bootmode_set() - Zephyr 4.x bootloader entry */
#include <zephyr/drivers/led.h>  /* For PWM backlight control */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <lvgl.h>
#include <zmk/display.h>
#include <zmk/display/status_screen.h>
#include <zmk/event_manager.h>
#include <zmk/status_scanner.h>
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
#include <zmk/usb.h>
#endif
#include "events/swipe_gesture_event.h"
#include "fonts.h"  /* NerdFont declarations */
#include "fonts_carrefinho.h"  /* DINishExpanded_Light_36 */
#include "keymap_overlay_data.h"  /* Prospector Modo B 38-key layout table */
#include "touch_handler.h"  /* For LVGL input device registration */
#include "brightness_control.h"  /* For auto brightness sensor control */
#include "display_settings.h"   /* NVS persistence for display settings */
#include "prospector_layouts.h"  /* Carrefinho-inspired display layouts */
#include "fault_recovery.h"      /* Crash recovery + display watchdog feed */

LOG_MODULE_REGISTER(display_screen, LOG_LEVEL_INF);

/* ========== Pending Display Data from scanner_core.c ========== */
/* Work queue sets data + flag, LVGL timer here processes it on the display
 * thread. struct pending_display_data + getter declarations come from
 * zmk/scanner_core.h - NEVER redefine them locally (a drifted local copy once
 * caused an 8-byte stack overwrite in scanner_get_pending_update). */
#include <zmk/scanner_core.h>

/* LVGL timer for processing pending updates in main thread */
static lv_timer_t *pending_update_timer = NULL;

/* ========== Screen State Management ========== */
enum screen_state {
    SCREEN_MAIN = 0,
    SCREEN_DISPLAY_SETTINGS,
    SCREEN_SYSTEM_SETTINGS,
    SCREEN_KEYBOARD_SELECT,
    SCREEN_PROSPECTOR_DISPLAY,
};

static enum screen_state current_screen = SCREEN_MAIN;
static lv_obj_t *screen_obj = NULL;

/* Transition protection flag - checked by work queues */
volatile bool transition_in_progress = false;

/* Prospector Display active flag - modifies data routing */
volatile bool prospector_display_active = false;

/* Pending swipe direction - set by ISR listener, processed by LVGL timer */
static volatile enum swipe_direction pending_swipe = SWIPE_DIRECTION_NONE;
static lv_timer_t *swipe_process_timer = NULL;

/* Auto brightness timer - reads sensor and adjusts brightness when auto mode enabled */
static lv_timer_t *auto_brightness_timer = NULL;
#define AUTO_BRIGHTNESS_INTERVAL_MS 1000  /* Check sensor every 1 second */
static void auto_brightness_timer_cb(lv_timer_t *timer);
static bool ds_auto_brightness_enabled = false;

/* Create the 1s sensor-poll timer (display thread only). Shared by the
 * settings switch and boot-time restore of a persisted "auto" setting -
 * previously only the switch created it, so auto brightness silently did
 * nothing after every reboot until the user toggled the switch. */
static void start_auto_brightness_timer(void) {
    if (!ds_auto_brightness_enabled || !brightness_control_sensor_available()) {
        return;
    }
    if (!auto_brightness_timer) {
        auto_brightness_timer = lv_timer_create(auto_brightness_timer_cb, AUTO_BRIGHTNESS_INTERVAL_MS, NULL);
        LOG_INF("Auto brightness timer started (%d ms interval)", AUTO_BRIGHTNESS_INTERVAL_MS);
    }
    /* Trigger immediate sensor read */
    auto_brightness_timer_cb(NULL);
}

/* Forward declarations */
static void destroy_main_screen_widgets(void);
static void create_main_screen_widgets(void);
static void destroy_display_settings_widgets(void);
static void create_display_settings_widgets(void);
static void destroy_system_settings_widgets(void);
static void create_system_settings_widgets(void);
static void destroy_keyboard_select_widgets(void);
static void create_keyboard_select_widgets(void);
static void destroy_prospector_display_widgets(void);
static void create_prospector_display_widgets(void);
static void swipe_process_timer_cb(lv_timer_t *timer);

/* Display update functions - called from pending_update_timer_cb */
void display_update_device_name(const char *name);
void display_update_layer(int layer);
void display_update_layer_with_name(int layer, const char *layer_name);
void display_update_wpm(int wpm);
void display_update_connection(bool usb_rdy, bool ble_conn, bool ble_bond, int profile);
void display_update_modifiers(uint8_t mods);
void display_update_keyboard_battery_4(int bat0, int bat1, int bat2, int bat3);
void display_update_scanner_battery(int level);
void display_update_signal(int8_t rssi_val, float rate);

/* Custom slider state for inverted drag handling */
/* Due to 180° touch panel rotation, LVGL X decreases when user drags right */
/* We track touch position manually and invert the calculation */
static struct {
    lv_obj_t *active_slider;
    int32_t start_x;       /* Touch X at drag start */
    int32_t start_y;       /* Touch Y at drag start (for swipe detection) */
    int32_t start_value;   /* Slider value at drag start */
    int32_t current_value; /* Current calculated value (saved for RELEASED) */
    int32_t min_val;
    int32_t max_val;
    int32_t slider_width;  /* Slider track width in pixels */
    bool drag_cancelled;   /* True if vertical swipe detected - let swipe through */
} slider_drag_state = {0};

/* Threshold for detecting vertical swipe vs horizontal drag */
#define SLIDER_SWIPE_THRESHOLD 30

/* Modifier flag definitions (from status_advertisement.h) */
#define ZMK_MOD_FLAG_LCTL    (1 << 0)
#define ZMK_MOD_FLAG_LSFT    (1 << 1)
#define ZMK_MOD_FLAG_LALT    (1 << 2)
#define ZMK_MOD_FLAG_LGUI    (1 << 3)
#define ZMK_MOD_FLAG_RCTL    (1 << 4)
#define ZMK_MOD_FLAG_RSFT    (1 << 5)
#define ZMK_MOD_FLAG_RALT    (1 << 6)
#define ZMK_MOD_FLAG_RGUI    (1 << 7)

/* Font declarations */
LV_FONT_DECLARE(lv_font_montserrat_10);
LV_FONT_DECLARE(lv_font_montserrat_12);
LV_FONT_DECLARE(lv_font_montserrat_16);
LV_FONT_DECLARE(lv_font_montserrat_28);
LV_FONT_DECLARE(lv_font_unscii_8);
LV_FONT_DECLARE(lv_font_unscii_16);

/* ========== Cached data (updated by scanner, preserved across screen transitions) ========== */
static int active_layer = 0;
static int wpm_value = 0;
#define MAX_KB_BATTERIES 4
static int battery_values[MAX_KB_BATTERIES] = {0, 0, 0, 0};  /* Up to 4 keyboard batteries */
static int active_battery_count = 0;  /* How many batteries are active (>0) */
static int scanner_battery = 0;
static int8_t rssi = -100;  /* Default: very weak signal */
static int ble_profile = 0;
static bool usb_ready = false;
static bool ble_connected = false;
static bool ble_bonded = false;
static char cached_device_name[32] = "Scanning...";
static char cached_layer_name[8] = "---";
static uint8_t cached_modifiers = 0;

/* Static text buffers for lv_label_set_text_static()
 * Prevents LVGL internal memory allocation churn that causes
 * memory pool fragmentation over hours of continuous operation.
 * Each buffer persists for program lifetime - safe for LVGL static text. */
static char stbuf_rssi[16] = "--dBm";
static char stbuf_wpm[8] = "0w";
static char stbuf_layer_name[8] = "---";
static char stbuf_scanner_bat[8] = "?";
static char stbuf_kb_bat[MAX_KB_BATTERIES][16] = {"L --", "R --", "", ""};
static char stbuf_transport[48] = "";

/* ========== PWM Backlight Control ========== */
#if DT_HAS_COMPAT_STATUS_OKAY(pwm_leds)
#define BACKLIGHT_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(pwm_leds)
static const struct device *backlight_dev = DEVICE_DT_GET(BACKLIGHT_NODE);
#else
static const struct device *backlight_dev = NULL;
#endif

static void set_pwm_brightness(uint8_t brightness) {
    if (!backlight_dev || !device_is_ready(backlight_dev)) {
        LOG_WRN("Backlight device not ready");
        return;
    }
    /* Ensure minimum brightness of 1% to prevent screen from going completely dark */
    if (brightness < 1) {
        brightness = 1;
    }
#if IS_ENABLED(CONFIG_ILI9341)
    uint8_t pwm_value = brightness;        /* Active-HIGH LED pin on 2.8" ILI9341 */
#else
    /* INVERT: Backlight circuit is inverted (100% PWM = dark, 0% = bright)
     * So we invert: user's 100% brightness → 0% PWM duty, 1% brightness → 99% PWM */
    uint8_t pwm_value = 100 - brightness;
#endif
    int ret = led_set_brightness(backlight_dev, 0, pwm_value);
    if (ret < 0) {
        LOG_ERR("Failed to set brightness: %d", ret);
    } else {
        LOG_INF("Backlight: user=%d%% -> PWM=%d%%", brightness, pwm_value);
    }
}

/* ========== Widget references (NO CONTAINERS) ========== */

/* Top & bottom dividers */
static lv_obj_t *top_divider = NULL;
static lv_obj_t *bottom_divider = NULL;

/* Device name */
static lv_obj_t *device_name_label = NULL;

/* Scanner battery */
static lv_obj_t *scanner_bat_icon = NULL;
static lv_obj_t *scanner_bat_pct = NULL;

/* WPM */
static lv_obj_t *wpm_value_label = NULL;

/* Connection status */
static lv_obj_t *transport_label = NULL;

/* Layer - Name + Indicator Dots */
static lv_obj_t *layer_name_label = NULL;
static lv_obj_t *layer_dots[10] = {NULL};
static int layer_dot_count = 0;

/* Modo B Live Keymap Grid (38-key Totem) */
static lv_obj_t *km_key_boxes[KM_KEY_COUNT] = {NULL};
static lv_obj_t *km_key_labels[KM_KEY_COUNT] = {NULL};
static int last_grid_layer = -1;
static uint8_t last_grid_mods = 0xFF;
static bool last_grid_scanning = true;

/* Main screen render caches (skip redundant LVGL invalidations / SPI flushes) */
static char last_rendered_device_name[32] = "";
static int last_rendered_layer = -1;
static int last_rendered_dot_count = -1;
static char last_rendered_layer_name[8] = "";
static int last_rendered_wpm = -1;
static bool last_rendered_conn_valid = false;
static bool last_rendered_usb = false;
static bool last_rendered_ble_conn = false;
static bool last_rendered_ble_bond = false;
static int last_rendered_profile = -1;
static uint8_t last_rendered_mod_bits = 0xFF;
static int last_rendered_kb_bat[MAX_KB_BATTERIES] = {-1, -1, -1, -1};
static bool last_rendered_kb_bat_valid = false;
static int8_t last_rendered_rssi = -127;
static bool last_rendered_rssi_valid = false;

static void reset_main_screen_render_cache(void) {
    last_grid_layer = -1;
    last_grid_mods = 0xFF;
    last_grid_scanning = true;
    last_rendered_device_name[0] = '\0';
    last_rendered_layer = -1;
    last_rendered_dot_count = -1;
    last_rendered_layer_name[0] = '\0';
    last_rendered_wpm = -1;
    last_rendered_conn_valid = false;
    last_rendered_usb = false;
    last_rendered_ble_conn = false;
    last_rendered_ble_bond = false;
    last_rendered_profile = -1;
    last_rendered_mod_bits = 0xFF;
    for (int i = 0; i < MAX_KB_BATTERIES; i++) {
        last_rendered_kb_bat[i] = -1;
    }
    last_rendered_kb_bat_valid = false;
    last_rendered_rssi = -127;
    last_rendered_rssi_valid = false;
}

/* Bottom modifier badges (C, A, G, S) */
static lv_obj_t *mod_badges[4] = {NULL};

/* Keyboard battery - compact bottom bar slots */
static lv_obj_t *kb_bat_bar[MAX_KB_BATTERIES] = {NULL};
static lv_obj_t *kb_bat_pct[MAX_KB_BATTERIES] = {NULL};

/* Signal status */
static lv_obj_t *rssi_label = NULL;

/* ========== Display Settings Screen Widgets (NO CONTAINER) ========== */
static lv_obj_t *ds_title_label = NULL;
static lv_obj_t *ds_brightness_label = NULL;
static lv_obj_t *ds_auto_label = NULL;
static lv_obj_t *ds_auto_switch = NULL;
static lv_obj_t *ds_brightness_slider = NULL;
static lv_obj_t *ds_brightness_value = NULL;
static lv_obj_t *ds_battery_label = NULL;
static lv_obj_t *ds_battery_switch = NULL;
static lv_obj_t *ds_layer_label = NULL;
static lv_obj_t *ds_layer_slider = NULL;
static lv_obj_t *ds_layer_value = NULL;
static lv_obj_t *ds_slide_label = NULL;
static lv_obj_t *ds_slide_switch = NULL;
static lv_obj_t *ds_nav_hint = NULL;

/* Display Settings State (persists across screen transitions, backed by NVS) */
/* ds_auto_brightness_enabled is declared near AUTO_BRIGHTNESS_INTERVAL_MS */
static uint8_t ds_manual_brightness = 65;
/* Battery visible if CONFIG_PROSPECTOR_BATTERY_SUPPORT=y in config */
static bool ds_battery_visible = IS_ENABLED(CONFIG_PROSPECTOR_BATTERY_SUPPORT);
static uint8_t ds_max_layers = 7;
static bool ds_layer_slide_mode = IS_ENABLED(CONFIG_PROSPECTOR_LAYER_SLIDE_DEFAULT);

/* Load persisted settings from NVS into display state variables */
static void load_display_settings(void) {
    display_settings_init();
    ds_auto_brightness_enabled = display_settings_get_auto_brightness();
    ds_manual_brightness = display_settings_get_manual_brightness();
    ds_max_layers = display_settings_get_max_layers();
    ds_layer_slide_mode = display_settings_get_layer_slide_mode();
    ds_battery_visible = display_settings_get_battery_visible();
    LOG_INF("NVS settings loaded: bright=%d/%d%%, layers=%d, slide=%d, batviz=%d",
            ds_auto_brightness_enabled, ds_manual_brightness,
            ds_max_layers, ds_layer_slide_mode, ds_battery_visible);

    /* Apply saved brightness setting */
    if (ds_auto_brightness_enabled) {
        brightness_control_set_auto(true);
        start_auto_brightness_timer();
    } else {
        set_pwm_brightness(ds_manual_brightness);
    }
}

/* Forward declarations for Modo B main screen helpers */
static void create_layer_name_widgets(lv_obj_t *parent);
static void destroy_layer_name_widgets(void);
static void update_layer_name_widgets(int layer, const char *layer_name, bool animate);
static void create_keymap_grid(lv_obj_t *parent);
static void destroy_keymap_grid(void);
static void update_keymap_grid(int layer, uint8_t mods, bool is_scanning);
static void create_main_screen_widgets_on(lv_obj_t *parent);

/* UI interaction flag - prevents swipe during slider drag */
static bool ui_interaction_active = false;

/* LVGL input device registration flag - register once when first settings screen shown */
static bool lvgl_indev_registered = false;

/* ========== System Settings Screen Widgets (NO CONTAINER) ========== */
static lv_obj_t *ss_title_label = NULL;
static lv_obj_t *ss_version_label = NULL;
static lv_obj_t *ss_kb_version_label = NULL;
static lv_obj_t *ss_bootloader_btn = NULL;
static lv_obj_t *ss_reset_btn = NULL;
static lv_obj_t *ss_nav_hint = NULL;

/* ========== Keyboard Select Screen Widgets (NO CONTAINER) ========== */
#define KS_MAX_KEYBOARDS 6  /* Maximum displayable keyboards */
static lv_obj_t *ks_title_label = NULL;
static lv_obj_t *ks_nav_hint = NULL;
static lv_timer_t *ks_update_timer = NULL;
static int ks_selected_keyboard = -1;  /* Currently selected keyboard index */

/* Per-keyboard entry widgets */
struct ks_keyboard_entry {
    lv_obj_t *container;     /* Clickable container */
    lv_obj_t *name_label;    /* Keyboard name */
    lv_obj_t *rssi_bar;      /* Signal strength bar */
    lv_obj_t *rssi_label;    /* RSSI dBm value */
    lv_obj_t *channel_badge; /* Channel number badge */
    int keyboard_index;      /* Index in scanner's keyboard array */
};
static struct ks_keyboard_entry ks_entries[KS_MAX_KEYBOARDS] = {0};
static uint8_t ks_entry_count = 0;

/* Channel selector UI in keyboard select header */
static lv_obj_t *ks_channel_container = NULL;  /* Tappable channel display */
static lv_obj_t *ks_channel_value = NULL;

/* Channel popup UI */
static lv_obj_t *ks_channel_popup = NULL;
static lv_obj_t *ks_channel_popup_btns[11] = {NULL};  /* 0-9 + All(10) */

/* Runtime channel (defined in system_settings_widget.c, fallback here) */
/* Default to CHANNEL_ALL (10) = show all keyboards */
static uint8_t ks_runtime_channel = 10;  /* CHANNEL_ALL */
static bool ks_channel_initialized = false;

/* Channel color palette (pastel colors for good visibility) */
static lv_color_t get_channel_color(uint8_t channel) {
    switch (channel) {
        case 1: return lv_color_hex(0xFF6B6B);  /* Red */
        case 2: return lv_color_hex(0xFFA94D);  /* Orange */
        case 3: return lv_color_hex(0xFFE066);  /* Yellow */
        case 4: return lv_color_hex(0x69DB7C);  /* Green */
        case 5: return lv_color_hex(0x4DABF7);  /* Blue */
        case 6: return lv_color_hex(0xB197FC);  /* Purple */
        case 7: return lv_color_hex(0xF783AC);  /* Pink */
        case 8: return lv_color_hex(0x66D9E8);  /* Cyan */
        case 9: return lv_color_hex(0xDEE2E6);  /* Gray */
        default: return lv_color_hex(0x808080); /* Default gray for Ch0/All */
    }
}

/* Channel functions - try to use system_settings_widget.c version if available */
__attribute__((weak)) uint8_t scanner_get_runtime_channel(void) {
    if (!ks_channel_initialized) {
        ks_runtime_channel = 10;  /* Default: All (CHANNEL_ALL=10) */
        ks_channel_initialized = true;
    }
    return ks_runtime_channel;
}

__attribute__((weak)) void scanner_set_runtime_channel(uint8_t channel) {
    ks_runtime_channel = channel;
    ks_channel_initialized = true;
    LOG_INF("Channel set to %d", channel);
}

/* ========== Color functions ========== */

static lv_color_t get_layer_color(int layer) {
    switch (layer) {
        case 0: return lv_color_hex(0x7DD3FC);  /* BASE */
        case 1: return lv_color_hex(0x6BCF7F);  /* NAV */
        case 2: return lv_color_hex(0xB19CD9);  /* FN */
        case 3: return lv_color_hex(0xFFD93D);  /* NUM */
        case 4: return lv_color_hex(0xFF9F43);  /* SYM */
        case 5: return lv_color_hex(0xFF6B9D);  /* MOUS */
        case 6: return lv_color_hex(0xFF5252);  /* SYS */
        case 7: return lv_color_hex(0x87CEEB);
        case 8: return lv_color_hex(0xF0E68C);
        case 9: return lv_color_hex(0xDDA0DD);
        default: return lv_color_white();
    }
}

static lv_color_t get_scanner_battery_color(int level) {
    if (level >= 80) return lv_color_hex(0x00FF00);
    else if (level >= 60) return lv_color_hex(0x7FFF00);
    else if (level >= 40) return lv_color_hex(0xFFFF00);
    else if (level >= 20) return lv_color_hex(0xFF7F00);
    else return lv_color_hex(0xFF0000);
}

static lv_color_t get_keyboard_battery_color(int level) {
    if (level >= 80) return lv_color_hex(0x00CC66);
    else if (level >= 60) return lv_color_hex(0x66CC00);
    else if (level >= 40) return lv_color_hex(0xFFCC00);
    else if (level >= 20) return lv_color_hex(0xFF8800);
    else return lv_color_hex(0xFF3333);
}

static const char* get_battery_icon(int level) {
    if (level >= 80) return LV_SYMBOL_BATTERY_FULL;
    else if (level >= 60) return LV_SYMBOL_BATTERY_3;
    else if (level >= 40) return LV_SYMBOL_BATTERY_2;
    else if (level >= 20) return LV_SYMBOL_BATTERY_1;
    else return LV_SYMBOL_BATTERY_EMPTY;
}

/* ========== Pending Update Timer Callback (runs in main thread) ========== */
static char last_keyboard_name[MAX_NAME_LEN] = "";  /* Track keyboard changes */

static void pending_update_timer_cb(lv_timer_t *timer) {
    ARG_UNUSED(timer);

    /* Watchdog feed FIRST - before any early return below. This timer is
     * the proof that the display thread is still ticking. */
    fault_recovery_display_alive();

    /* Heartbeat: log every 30 seconds to detect display thread hangs */
    static uint32_t heartbeat_counter = 0;
    if (++heartbeat_counter % 300 == 0) {  /* 300 × 100ms = 30s */
        LOG_INF("Display heartbeat #%u (screen=%d)", heartbeat_counter / 300, current_screen);
    }

    /* Ring buffer is drained by process_work in scanner_core.c (work queue context).
     * LVGL timer only handles display updates from pending_data. */

    /* Skip display updates during screen transitions (defensive guard) */
    if (transition_in_progress) {
        return;
    }

    /* Only process updates on main screen or prospector display */
    if (current_screen != SCREEN_MAIN && current_screen != SCREEN_PROSPECTOR_DISPLAY) {
        return;
    }

    /* Check for pending display update */
    struct pending_display_data data;
    if (scanner_get_pending_update(&data)) {
        /* Check if all keyboards have timed out */
        if (data.no_keyboards) {
            LOG_INF("All keyboards timed out - returning to Scanning... state");

            /* Reset display to initial "Scanning..." state */
            display_update_device_name("Scanning...");
            display_update_layer_with_name(0, "---");
            display_update_wpm(0);
            display_update_connection(false, false, false, 0);
            display_update_modifiers(0);
            display_update_keyboard_battery_4(0, 0, 0, 0);

            /* Clear last keyboard name so next keyboard triggers battery reposition */
            last_keyboard_name[0] = '\0';
            active_battery_count = -1;

            /* Apply timeout brightness if configured */
#ifdef CONFIG_PROSPECTOR_SCANNER_TIMEOUT_BRIGHTNESS
            if (CONFIG_PROSPECTOR_SCANNER_TIMEOUT_BRIGHTNESS > 0) {
                set_pwm_brightness(CONFIG_PROSPECTOR_SCANNER_TIMEOUT_BRIGHTNESS);
                LOG_INF("Timeout brightness set to %d%%", CONFIG_PROSPECTOR_SCANNER_TIMEOUT_BRIGHTNESS);
            }
#endif
            return;
        }

        /* Detect keyboard change - reset battery count to force full reposition */
        if (strcmp(last_keyboard_name, data.device_name) != 0) {
            LOG_INF("Keyboard changed: %s -> %s, resetting battery layout",
                    last_keyboard_name, data.device_name);
            strncpy(last_keyboard_name, data.device_name, MAX_NAME_LEN - 1);
            last_keyboard_name[MAX_NAME_LEN - 1] = '\0';
            active_battery_count = -1;  /* Force reposition on next battery update */

            /* Restore normal brightness when keyboard activity resumes */
#ifdef CONFIG_PROSPECTOR_FIXED_BRIGHTNESS
            set_pwm_brightness(CONFIG_PROSPECTOR_FIXED_BRIGHTNESS);
            LOG_INF("Brightness restored to %d%%", CONFIG_PROSPECTOR_FIXED_BRIGHTNESS);
#endif
        }

        if (current_screen == SCREEN_PROSPECTOR_DISPLAY) {
            /* Route data to Prospector Display layouts */
            struct prospector_keyboard_data kb_data = {0};
            kb_data.active_layer = data.layer;
            kb_data.modifier_flags = data.modifiers;
            kb_data.wpm_value = data.wpm;
            kb_data.battery_level = data.bat[0];
            kb_data.peripheral_battery[0] = data.bat[1];
            kb_data.peripheral_battery[1] = data.bat[2];
            kb_data.peripheral_battery[2] = data.bat[3];
            kb_data.profile_slot = data.profile;
            kb_data.usb_connected = data.usb_ready;
            kb_data.ble_connected = data.ble_connected;
            kb_data.ble_bonded = data.ble_bonded;
            kb_data.has_dynamic_data = true;
            strncpy(kb_data.keyboard_name, data.device_name,
                    sizeof(kb_data.keyboard_name) - 1);
            /* Layer name from BLE advertisement (4 chars, not null-terminated) */
            memcpy(kb_data.current_layer_name, data.layer_name, 4);
            kb_data.current_layer_name[4] = '\0';
            prospector_layouts_update(&kb_data);
        } else {
            /* SCREEN_MAIN: Update YADS-style widgets */
            display_update_device_name(data.device_name);
            char lname[5];
            memcpy(lname, data.layer_name, 4);
            lname[4] = '\0';
            display_update_layer_with_name(data.layer, lname);
            display_update_wpm(data.wpm);
            display_update_connection(data.usb_ready, data.ble_connected,
                                      data.ble_bonded, data.profile);
            display_update_modifiers(data.modifiers);

            /* Battery update */
            if (data.bat[1] == 0 && data.bat[2] == 0 && data.bat[3] == 0) {
                display_update_keyboard_battery_4(data.bat[0], 0, 0, 0);
            } else {
                display_update_keyboard_battery_4(data.bat[0], data.bat[1],
                                                  data.bat[2], data.bat[3]);
            }
        }
    }

    /* Check for pending signal update (separate from main data, updates at 1Hz) */
    if (scanner_is_signal_pending()) {
        display_update_signal(scanner_signal_rssi, 0.0f);
    }

    /* Check for pending scanner battery update */
    int scanner_bat;
    if (scanner_get_pending_battery(&scanner_bat)) {
        display_update_scanner_battery(scanner_bat);
    }
}

/* ========== Main Screen Creation (NO CONTAINERS) ========== */

lv_obj_t *zmk_display_status_screen(void) {
    LOG_INF("=============================================");
    LOG_INF("=== Full Widget Test - NO CONTAINER ===");
    LOG_INF("=== All widgets use absolute positioning ===");
    LOG_INF("=============================================");

    /* Load persisted display settings from NVS flash */
    load_display_settings();

    /* Create main screen */
    LOG_INF("[INIT] Creating main_screen...");
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    LOG_INF("[INIT] main_screen created");

    /* Create Modo B live keymap main screen */
    create_main_screen_widgets_on(screen);
    last_grid_layer = -1;
    last_grid_mods = 0xFF;
    last_grid_scanning = true;
    update_layer_name_widgets(active_layer, cached_layer_name, false);

    LOG_INF("=============================================");
    LOG_INF("=== Full Widget Test Complete ===");
    LOG_INF("=== Swipe DOWN for Settings, UP to return ===");
    LOG_INF("=============================================");

    /* Save screen reference for screen transitions */
    screen_obj = screen;

    /* Check if Prospector Display layout is configured as default */
#if CONFIG_PROSPECTOR_DEFAULT_LAYOUT > 0
    /* Non-YADS layout selected: switch to Prospector Display immediately.
     * In non-touch mode this is the permanent screen.
     * In touch mode this is the initial screen (changeable via swipe). */
    {
        /* Destroy YADS widgets that were just created above */
        destroy_main_screen_widgets();
        lv_obj_clean(screen);
        lv_obj_set_style_bg_color(screen, lv_color_black(), 0);

        /* Create Prospector Display with configured layout */
        create_prospector_display_widgets();

        /* Override NVS-saved layout with Kconfig default on first boot */
        prospector_layout_t kconfig_layout = (prospector_layout_t)CONFIG_PROSPECTOR_DEFAULT_LAYOUT;
        if (prospector_layouts_get_style() != kconfig_layout) {
            prospector_layouts_set_style(kconfig_layout);
        }

        current_screen = SCREEN_PROSPECTOR_DISPLAY;
        LOG_INF("Default layout: %s (from Kconfig)",
                prospector_layouts_get_name(kconfig_layout));
    }
#else
    current_screen = SCREEN_MAIN;
#endif

    /* Register LVGL timer for swipe processing in main thread
     * This timer checks the pending_swipe flag every 50ms and processes
     * screen transitions safely in the LVGL timer context (main thread).
     *
     * DESIGN: ISR sets flag → LVGL timer processes → Thread-safe LVGL ops
     */
    if (!swipe_process_timer) {
        swipe_process_timer = lv_timer_create(swipe_process_timer_cb, 50, NULL);
        LOG_INF("Swipe processing timer registered (50ms interval)");
    }

    /* Create pending update timer - processes Work Queue data in main thread */
    if (!pending_update_timer) {
        pending_update_timer = lv_timer_create(pending_update_timer_cb, 100, NULL);
        LOG_INF("Pending update timer registered (100ms interval)");
    }

    return screen;
}

/* ========== Widget Update Functions (called from scanner_core.c) ========== */

void display_update_device_name(const char *name) {
    if (name) {
        strncpy(cached_device_name, name, sizeof(cached_device_name) - 1);
        cached_device_name[sizeof(cached_device_name) - 1] = '\0';
    }
    if (device_name_label && name &&
        strcmp(last_rendered_device_name, cached_device_name) != 0) {
        strncpy(last_rendered_device_name, cached_device_name,
                sizeof(last_rendered_device_name) - 1);
        last_rendered_device_name[sizeof(last_rendered_device_name) - 1] = '\0';
        lv_label_set_text_static(device_name_label, cached_device_name);
    }
}

void display_update_scanner_battery(int level) {
    scanner_battery = level;

    /* If scanner battery widget is disabled via settings, hide it */
    if (!ds_battery_visible) {
        if (scanner_bat_icon) lv_obj_set_style_opa(scanner_bat_icon, 0, 0);
        if (scanner_bat_pct) lv_obj_set_style_opa(scanner_bat_pct, 0, 0);
        return;
    }

    /* Check if USB is connected (= charging) */
    bool is_charging = false;
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    is_charging = zmk_usb_is_powered();
#endif

    /* Charging: Blue color (0x007FFF), show charge symbol + battery icon */
    lv_color_t display_color = is_charging ? lv_color_hex(0x007FFF) : get_scanner_battery_color(level);

    if (scanner_bat_icon) {
        lv_obj_set_style_opa(scanner_bat_icon, 255, 0);  /* Ensure visible */
        if (is_charging) {
            /* Show charge symbol + battery icon, move 3px left to accommodate wider icon */
            static char combined_icon[16];
            snprintf(combined_icon, sizeof(combined_icon), LV_SYMBOL_CHARGE "%s", get_battery_icon(level));
            lv_label_set_text_static(scanner_bat_icon, combined_icon);
            lv_obj_set_pos(scanner_bat_icon, 213, 4);  /* 3px left when charging */
        } else {
            lv_label_set_text_static(scanner_bat_icon, get_battery_icon(level));
            lv_obj_set_pos(scanner_bat_icon, 216, 4);  /* Normal position */
        }
        lv_obj_set_style_text_color(scanner_bat_icon, display_color, 0);
    }

    if (scanner_bat_pct) {
        lv_obj_set_style_opa(scanner_bat_pct, 255, 0);  /* Ensure visible */
        snprintf(stbuf_scanner_bat, sizeof(stbuf_scanner_bat), "%d", level);
        lv_label_set_text_static(scanner_bat_pct, stbuf_scanner_bat);
        lv_obj_set_style_text_color(scanner_bat_pct, display_color, 0);
    }
}

/* Format 4-char layer name from BLE payload into uppercase display string */
static void format_layer_name(int layer, const char *layer_name, char *out, size_t out_size) {
    if (!out || out_size == 0) return;

    char clean[8];
    size_t j = 0;
    if (layer_name) {
        for (size_t i = 0; i < 4 && layer_name[i] != '\0' && j < sizeof(clean) - 1; i++) {
            unsigned char c = (unsigned char)layer_name[i];
            if (c == ' ' || c < 0x20 || c >= 0x7F) {
                continue;
            }
            clean[j++] = (char)toupper(c);
        }
    }
    clean[j] = '\0';

    if (j == 0) {
        snprintf(out, out_size, "L%d", layer);
    } else {
        snprintf(out, out_size, "%s", clean);
    }
}

#if IS_ENABLED(CONFIG_ILI9341)
#define KM_SCREEN_W          320
#define KM_BAR_PAD_X         8
#define KM_LAYER_NAME_X      8
#define KM_LAYER_DOTS_X0     84
#define KM_LAYER_DOTS_STEP   12
#define KM_WPM_X             182
#define KM_BAT_SLOT_W2       60
#define KM_BAT_STEP_X2       66
#define KM_BAT_SLOT_W4       30
#define KM_BAT_STEP_X4       33
#define KM_MOD_X0            150
#define KM_MOD_STEP_X        16
#define KM_DIVIDER_HEX       0x3B4559
#define KM_DEVNAME_HEX       0xCBD5E1
#define KM_RSSI_HEX          0x94A3B8
#define KM_MOD_INACTIVE_HEX  0x475569
#else
#define KM_SCREEN_W          280
#define KM_BAR_PAD_X         6
#define KM_LAYER_NAME_X      6
#define KM_LAYER_DOTS_X0     72
#define KM_LAYER_DOTS_STEP   10
#define KM_WPM_X             152
#define KM_BAT_SLOT_W2       54
#define KM_BAT_STEP_X2       60
#define KM_BAT_SLOT_W4       28
#define KM_BAT_STEP_X4       31
#define KM_MOD_X0            132
#define KM_MOD_STEP_X        14
#define KM_DIVIDER_HEX       0x262626
#define KM_DEVNAME_HEX       0xA0A0A0
#define KM_RSSI_HEX          0x666666
#define KM_MOD_INACTIVE_HEX  0x333333
#endif

/* Top bar: compact layer name + circular indicator dots */
static void create_layer_name_widgets(lv_obj_t *parent) {
    layer_name_label = lv_label_create(parent);
    lv_obj_set_style_text_font(layer_name_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(layer_name_label, get_layer_color(0), 0);
    lv_obj_set_style_text_opa(layer_name_label, LV_OPA_COVER, 0);
    lv_label_set_text_static(layer_name_label, stbuf_layer_name);
    lv_obj_set_pos(layer_name_label, KM_LAYER_NAME_X, 4);

    int num_layers = ds_max_layers;
    if (num_layers < 1) num_layers = 1;
    if (num_layers > 10) num_layers = 10;
    layer_dot_count = num_layers;

    for (int i = 0; i < 10; i++) {
        layer_dots[i] = lv_obj_create(parent);
        lv_obj_remove_style_all(layer_dots[i]);
        lv_obj_set_style_radius(layer_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(layer_dots[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(layer_dots[i], 0, 0);
        lv_obj_set_style_pad_all(layer_dots[i], 0, 0);
        if (i >= num_layers) {
            lv_obj_add_flag(layer_dots[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void destroy_layer_name_widgets(void) {
    if (layer_name_label) {
        lv_obj_del(layer_name_label);
        layer_name_label = NULL;
    }
    for (int i = 0; i < 10; i++) {
        if (layer_dots[i]) {
            lv_obj_del(layer_dots[i]);
            layer_dots[i] = NULL;
        }
    }
    layer_dot_count = 0;
}

/* Totem 38-key screen geometry */
static const struct {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
} km_key_geom[KM_KEY_COUNT] = {
#if IS_ENABLED(CONFIG_ILI9341)
    /* 320x240 landscape layout */
    /* Row 0 Left (0..4) */
    { 22, 31, 25, 38 }, { 49, 31, 25, 38 }, { 76, 31, 25, 38 }, { 103, 31, 25, 38 }, { 130, 31, 25, 38 },
    /* Row 0 Right (5..9) */
    { 165, 31, 25, 38 }, { 192, 31, 25, 38 }, { 219, 31, 25, 38 }, { 246, 31, 25, 38 }, { 273, 31, 25, 38 },
    /* Row 1 Left (10..14) */
    { 22, 73, 25, 38 }, { 49, 73, 25, 38 }, { 76, 73, 25, 38 }, { 103, 73, 25, 38 }, { 130, 73, 25, 38 },
    /* Row 1 Right (15..19) */
    { 165, 73, 25, 38 }, { 192, 73, 25, 38 }, { 219, 73, 25, 38 }, { 246, 73, 25, 38 }, { 273, 73, 25, 38 },
    /* Row 2 Outer Left (20) + Left (21..25) */
    { 2, 115, 18, 38 },
    { 22, 115, 25, 38 }, { 49, 115, 25, 38 }, { 76, 115, 25, 38 }, { 103, 115, 25, 38 }, { 130, 115, 25, 38 },
    /* Row 2 Right (26..30) + Outer Right (31) */
    { 165, 115, 25, 38 }, { 192, 115, 25, 38 }, { 219, 115, 25, 38 }, { 246, 115, 25, 38 }, { 273, 115, 25, 38 },
    { 300, 115, 18, 38 },
    /* Row 3 Thumbs Left (32..34) & Right (35..37) */
    { 29, 158, 40, 36 }, { 72, 158, 40, 36 }, { 115, 158, 40, 36 },
    { 165, 158, 40, 36 }, { 208, 158, 40, 36 }, { 251, 158, 40, 36 },
#else
    /* 280x240 landscape layout */
    /* Row 0 Left (0..4) */
    { 18, 31, 23, 38 }, { 42, 31, 23, 38 }, { 66, 31, 23, 38 }, { 90, 31, 23, 38 }, { 114, 31, 23, 38 },
    /* Row 0 Right (5..9) */
    { 143, 31, 23, 38 }, { 167, 31, 23, 38 }, { 191, 31, 23, 38 }, { 215, 31, 23, 38 }, { 239, 31, 23, 38 },
    /* Row 1 Left (10..14) */
    { 18, 73, 23, 38 }, { 42, 73, 23, 38 }, { 66, 73, 23, 38 }, { 90, 73, 23, 38 }, { 114, 73, 23, 38 },
    /* Row 1 Right (15..19) */
    { 143, 73, 23, 38 }, { 167, 73, 23, 38 }, { 191, 73, 23, 38 }, { 215, 73, 23, 38 }, { 239, 73, 23, 38 },
    /* Row 2 Outer Left (20) + Left (21..25) */
    { 1, 115, 16, 38 },
    { 18, 115, 23, 38 }, { 42, 115, 23, 38 }, { 66, 115, 23, 38 }, { 90, 115, 23, 38 }, { 114, 115, 23, 38 },
    /* Row 2 Right (26..30) + Outer Right (31) */
    { 143, 115, 23, 38 }, { 167, 115, 23, 38 }, { 191, 115, 23, 38 }, { 215, 115, 23, 38 }, { 239, 115, 23, 38 },
    { 263, 115, 16, 38 },
    /* Row 3 Thumbs Left (32..34) & Right (35..37) */
    { 29, 158, 34, 36 }, { 66, 158, 34, 36 }, { 103, 158, 34, 36 },
    { 143, 158, 34, 36 }, { 180, 158, 34, 36 }, { 217, 158, 34, 36 },
#endif
};

static void create_keymap_grid(lv_obj_t *parent) {
    for (int i = 0; i < KM_KEY_COUNT; i++) {
        lv_obj_t *box = lv_obj_create(parent);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, km_key_geom[i].w, km_key_geom[i].h);
        lv_obj_set_pos(box, km_key_geom[i].x, km_key_geom[i].y);
        lv_obj_set_style_radius(box, 4, 0);
        lv_obj_set_style_border_width(box, 1, 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_border_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(box, 0, 0);
        lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(box);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_line_space(lbl, -1, 0);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text_static(lbl, "");
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);

        km_key_boxes[i] = box;
        km_key_labels[i] = lbl;
    }
    last_grid_layer = -1;
    last_grid_mods = 0xFF;
    last_grid_scanning = true;
}

static void destroy_keymap_grid(void) {
    for (int i = 0; i < KM_KEY_COUNT; i++) {
        if (km_key_boxes[i]) {
            lv_obj_del(km_key_boxes[i]);
            km_key_boxes[i] = NULL;
            km_key_labels[i] = NULL;
        }
    }
    last_grid_layer = -1;
    last_grid_mods = 0xFF;
}

static uint8_t normalize_mod_bits(uint8_t mods) {
    uint8_t bits = 0;
    if (mods & (ZMK_MOD_FLAG_LCTL | ZMK_MOD_FLAG_RCTL)) bits |= KM_MOD_CTL;
    if (mods & (ZMK_MOD_FLAG_LALT | ZMK_MOD_FLAG_RALT)) bits |= KM_MOD_ALT;
    if (mods & (ZMK_MOD_FLAG_LGUI | ZMK_MOD_FLAG_RGUI)) bits |= KM_MOD_GUI;
    if (mods & (ZMK_MOD_FLAG_LSFT | ZMK_MOD_FLAG_RSFT)) bits |= KM_MOD_SHF;
    return bits;
}

static void update_keymap_grid(int layer, uint8_t mods, bool is_scanning) {
    if (current_screen != SCREEN_MAIN || !km_key_boxes[0]) {
        return;
    }

    int grid_layer = (layer >= 0 && layer < KM_LAYER_COUNT) ? layer : 0;
    uint8_t mod_bits = is_scanning ? 0 : normalize_mod_bits(mods);

    if (grid_layer == last_grid_layer && mod_bits == last_grid_mods && is_scanning == last_grid_scanning) {
        return;
    }
    last_grid_layer = grid_layer;
    last_grid_mods = mod_bits;
    last_grid_scanning = is_scanning;

    lv_color_t layer_accent = get_layer_color(grid_layer);

    for (int i = 0; i < KM_KEY_COUNT; i++) {
        lv_obj_t *box = km_key_boxes[i];
        lv_obj_t *lbl = km_key_labels[i];
        if (!box || !lbl) continue;

        const struct km_key_entry *entry = &km_layers[grid_layer][i];
        lv_label_set_text_static(lbl, entry->label);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);

        lv_color_t bg;
        lv_color_t border;
        lv_color_t fg;

#if IS_ENABLED(CONFIG_ILI9341)
        /* High-contrast palette tuned for 2.8" TN ILI9341 panel */
        if (is_scanning) {
            bg = lv_color_hex(0x111622);
            border = lv_color_hex(0x334155);
            fg = lv_color_hex(0x94A3B8);
        } else if ((entry->mod_mask & mod_bits) != 0) {
            bg = lv_color_hex(0x0284C7);
            border = lv_color_hex(0x7DD3FC);
            fg = lv_color_white();
        } else {
            switch (entry->kind) {
                case KM_TRANS:
                    bg = lv_color_hex(0x000000);
                    border = lv_color_hex(0x262E3D);
                    fg = lv_color_hex(0x64748B);
                    break;
                case KM_MOD:
                    bg = lv_color_hex(0x172B4D);
                    border = lv_color_hex(0x3B82F6);
                    fg = lv_color_hex(0xBAE6FD);
                    break;
                case KM_LAYER:
                    bg = lv_color_hex(0x2B2212);
                    border = (grid_layer == 0) ? lv_color_hex(0xF59E0B) : layer_accent;
                    fg = lv_color_hex(0xFEF08A);
                    break;
                case KM_ACTION:
                    bg = lv_color_hex(0x112E2A);
                    border = lv_color_hex(0x10B981);
                    fg = lv_color_hex(0xA7F3D0);
                    break;
                case KM_NORMAL:
                default:
                    bg = lv_color_hex(0x1B2230);
                    border = lv_color_hex(0x4B5B78);
                    fg = lv_color_white();
                    break;
            }
        }
#else
        if (is_scanning) {
            bg = lv_color_hex(0x0D0F14);
            border = lv_color_hex(0x1F2430);
            fg = lv_color_hex(0x64748B);
        } else if ((entry->mod_mask & mod_bits) != 0) {
            bg = lv_color_hex(0x0369A1);
            border = lv_color_hex(0x38BDF8);
            fg = lv_color_white();
        } else {
            switch (entry->kind) {
                case KM_TRANS:
                    bg = lv_color_hex(0x090B0E);
                    border = lv_color_hex(0x1B1F27);
                    fg = lv_color_hex(0x475569);
                    break;
                case KM_MOD:
                    bg = lv_color_hex(0x141926);
                    border = lv_color_hex(0x334155);
                    fg = lv_color_hex(0x93C5FD);
                    break;
                case KM_LAYER:
                    bg = lv_color_hex(0x181A24);
                    border = (grid_layer == 0) ? lv_color_hex(0x4B5563) : layer_accent;
                    fg = lv_color_hex(0xFDE68A);
                    break;
                case KM_ACTION:
                    bg = lv_color_hex(0x161E1D);
                    border = lv_color_hex(0x2D4742);
                    fg = lv_color_hex(0xA7F3D0);
                    break;
                case KM_NORMAL:
                default:
                    bg = lv_color_hex(0x12151C);
                    border = lv_color_hex(0x2B3242);
                    fg = lv_color_hex(0xE5E7EB);
                    break;
            }
        }
#endif

        lv_obj_set_style_bg_color(box, bg, 0);
        lv_obj_set_style_border_color(box, border, 0);
        lv_obj_set_style_text_color(lbl, fg, 0);
    }
}

/* Update top-bar layer name, indicator dots, and Modo B keymap grid */
static void update_layer_name_widgets(int layer, const char *layer_name, bool animate) {
    ARG_UNUSED(animate);

    const char *src_name = layer_name;
    if ((!src_name || src_name[0] == '\0') && layer >= 0 && layer < KM_LAYER_COUNT) {
        src_name = km_layer_names[layer];
    }

    format_layer_name(layer, src_name, stbuf_layer_name, sizeof(stbuf_layer_name));
    strncpy(cached_layer_name, stbuf_layer_name, sizeof(cached_layer_name) - 1);
    cached_layer_name[sizeof(cached_layer_name) - 1] = '\0';

    if (current_screen != SCREEN_MAIN || !layer_name_label) {
        return;
    }

    bool is_placeholder = (strcmp(stbuf_layer_name, "---") == 0);
    if (layer != last_rendered_layer || ds_max_layers != last_rendered_dot_count ||
        strcmp(stbuf_layer_name, last_rendered_layer_name) != 0) {
        last_rendered_layer = layer;
        last_rendered_dot_count = ds_max_layers;
        strncpy(last_rendered_layer_name, stbuf_layer_name,
                sizeof(last_rendered_layer_name) - 1);
        last_rendered_layer_name[sizeof(last_rendered_layer_name) - 1] = '\0';

        lv_color_t active_color = is_placeholder
            ? lv_color_make(0x80, 0x80, 0x80)
            : get_layer_color(layer);

        lv_obj_set_style_text_color(layer_name_label, active_color, 0);
        lv_label_set_text_static(layer_name_label, stbuf_layer_name);

        int num_layers = ds_max_layers;
        if (num_layers < 1) num_layers = 1;
        if (num_layers > 10) num_layers = 10;
        layer_dot_count = num_layers;

        int spacing = KM_LAYER_DOTS_STEP;
        int first_cx = KM_LAYER_DOTS_X0;

        for (int i = 0; i < 10; i++) {
            if (!layer_dots[i]) continue;

            if (i >= num_layers) {
                lv_obj_add_flag(layer_dots[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }

            lv_obj_clear_flag(layer_dots[i], LV_OBJ_FLAG_HIDDEN);
            int cx = first_cx + (i * spacing);
            bool is_active = (!is_placeholder && i == layer);
            if (is_active) {
                lv_obj_set_size(layer_dots[i], 7, 7);
                lv_obj_set_pos(layer_dots[i], cx - 3, 9);
                lv_obj_set_style_bg_color(layer_dots[i], active_color, 0);
                lv_obj_set_style_bg_opa(layer_dots[i], LV_OPA_COVER, 0);
            } else {
                lv_obj_set_size(layer_dots[i], 5, 5);
                lv_obj_set_pos(layer_dots[i], cx - 2, 10);
                lv_obj_set_style_bg_color(layer_dots[i], lv_color_make(55, 55, 55), 0);
                lv_obj_set_style_bg_opa(layer_dots[i], LV_OPA_COVER, 0);
            }
        }
    }

    update_keymap_grid(layer, cached_modifiers, is_placeholder);
}

void display_update_layer_with_name(int layer, const char *layer_name) {
    if (layer < 0 || layer > 255) return;

    active_layer = layer;
    update_layer_name_widgets(layer, layer_name, true);
}

void display_update_layer(int layer) {
    display_update_layer_with_name(layer, cached_layer_name);
}

void display_update_wpm(int wpm) {
    wpm_value = wpm;  /* Cache for screen transitions */
    if (wpm_value_label && wpm != last_rendered_wpm) {
        last_rendered_wpm = wpm;
        snprintf(stbuf_wpm, sizeof(stbuf_wpm), "%dw", wpm);
        lv_label_set_text_static(wpm_value_label, stbuf_wpm);
    }
}

void display_update_connection(bool usb_rdy, bool ble_conn, bool ble_bond, int profile) {
    usb_ready = usb_rdy;
    ble_connected = ble_conn;
    ble_bonded = ble_bond;
    ble_profile = profile;

    if (transport_label &&
        (!last_rendered_conn_valid ||
         usb_rdy != last_rendered_usb ||
         ble_conn != last_rendered_ble_conn ||
         ble_bond != last_rendered_ble_bond ||
         profile != last_rendered_profile)) {
        last_rendered_conn_valid = true;
        last_rendered_usb = usb_rdy;
        last_rendered_ble_conn = ble_conn;
        last_rendered_ble_bond = ble_bond;
        last_rendered_profile = profile;

        if (usb_ready) {
            snprintf(stbuf_transport, sizeof(stbuf_transport), "#ffffff USB#");
        } else {
            const char *ble_color;
            if (ble_conn) {
                ble_color = "00ff00";
            } else if (ble_bond) {
                ble_color = "4A90E2";
            } else {
                ble_color = "ffffff";
            }
            snprintf(stbuf_transport, sizeof(stbuf_transport),
                     "#%s BLE %d#", ble_color, profile);
        }
        lv_label_set_text_static(transport_label, stbuf_transport);
    }
}

void display_update_modifiers(uint8_t mods) {
    cached_modifiers = mods;
    uint8_t mod_bits = normalize_mod_bits(mods);
    static const uint8_t badge_bits[4] = {KM_MOD_CTL, KM_MOD_ALT, KM_MOD_GUI, KM_MOD_SHF};

    if (mod_bits != last_rendered_mod_bits) {
        last_rendered_mod_bits = mod_bits;
        for (int i = 0; i < 4; i++) {
            if (mod_badges[i]) {
                lv_color_t col = (mod_bits & badge_bits[i])
                    ? lv_color_hex(0x38BDF8)
                    : lv_color_hex(KM_MOD_INACTIVE_HEX);
                lv_obj_set_style_text_color(mod_badges[i], col, 0);
            }
        }
    }

    update_keymap_grid(active_layer, mods, strcmp(stbuf_layer_name, "---") == 0);
}

void display_update_keyboard_battery_4(int bat0, int bat1, int bat2, int bat3) {
    static const char *const slot_tags[MAX_KB_BATTERIES] = {"L", "R", "A1", "A2"};
    int values[MAX_KB_BATTERIES] = {bat0, bat1, bat2, bat3};

    for (int i = 0; i < MAX_KB_BATTERIES; i++) {
        battery_values[i] = values[i];
    }

    if (last_rendered_kb_bat_valid && active_battery_count != -1 &&
        memcmp(values, last_rendered_kb_bat, sizeof(last_rendered_kb_bat)) == 0) {
        return;
    }

    int count = 0;
    for (int i = 0; i < MAX_KB_BATTERIES; i++) {
        last_rendered_kb_bat[i] = values[i];
        if (values[i] > 0) count++;
    }
    last_rendered_kb_bat_valid = true;
    active_battery_count = count;

    int show_slots = (count <= 2) ? 2 : count;
    int16_t slot_w = (show_slots <= 2) ? KM_BAT_SLOT_W2 : KM_BAT_SLOT_W4;
    int16_t step_x = (show_slots <= 2) ? KM_BAT_STEP_X2 : KM_BAT_STEP_X4;

    for (int i = 0; i < MAX_KB_BATTERIES; i++) {
        bool visible = (i < show_slots);
        int val = values[i];
        int16_t sx = KM_BAR_PAD_X + i * step_x;

        if (!visible) {
            if (kb_bat_bar[i]) lv_obj_set_style_opa(kb_bat_bar[i], 0, 0);
            if (kb_bat_pct[i]) lv_obj_set_style_opa(kb_bat_pct[i], 0, 0);
            continue;
        }

        if (kb_bat_bar[i]) {
            lv_obj_set_size(kb_bat_bar[i], slot_w, 4);
            lv_obj_set_pos(kb_bat_bar[i], sx, 226);
            lv_obj_set_style_opa(kb_bat_bar[i], LV_OPA_COVER, LV_PART_MAIN);
            if (val > 0) {
                lv_obj_set_style_bg_color(kb_bat_bar[i], lv_color_hex(0x202020), LV_PART_MAIN);
                lv_obj_set_style_opa(kb_bat_bar[i], LV_OPA_COVER, LV_PART_INDICATOR);
                lv_bar_set_value(kb_bat_bar[i], val, LV_ANIM_OFF);
                lv_obj_set_style_bg_color(kb_bat_bar[i], get_keyboard_battery_color(val), LV_PART_INDICATOR);
            } else {
                lv_obj_set_style_bg_color(kb_bat_bar[i], lv_color_hex(0x5A1A1A), LV_PART_MAIN);
                lv_obj_set_style_opa(kb_bat_bar[i], 0, LV_PART_INDICATOR);
                lv_bar_set_value(kb_bat_bar[i], 0, LV_ANIM_OFF);
            }
        }

        if (kb_bat_pct[i]) {
            lv_obj_set_pos(kb_bat_pct[i], sx, 209);
            lv_obj_set_width(kb_bat_pct[i], slot_w);
            lv_obj_set_style_opa(kb_bat_pct[i], LV_OPA_COVER, 0);
            if (val > 0) {
                if (show_slots <= 2) {
                    snprintf(stbuf_kb_bat[i], sizeof(stbuf_kb_bat[i]), "%s %d%%", slot_tags[i], val);
                } else {
                    snprintf(stbuf_kb_bat[i], sizeof(stbuf_kb_bat[i]), "%d%%", val);
                }
                lv_obj_set_style_text_color(kb_bat_pct[i], get_keyboard_battery_color(val), 0);
            } else {
                snprintf(stbuf_kb_bat[i], sizeof(stbuf_kb_bat[i]), "%s --", slot_tags[i]);
                lv_obj_set_style_text_color(kb_bat_pct[i], lv_color_hex(0xE63030), 0);
            }
            lv_label_set_text_static(kb_bat_pct[i], stbuf_kb_bat[i]);
        }
    }
}

/* Legacy 2-battery interface for backward compatibility */
void display_update_keyboard_battery(int left, int right) {
    display_update_keyboard_battery_4(left, right, 0, 0);
}

void display_update_signal(int8_t rssi_val, float rate) {
    ARG_UNUSED(rate);
    rssi = rssi_val;

    if (rssi_label && (!last_rendered_rssi_valid || last_rendered_rssi != rssi_val)) {
        last_rendered_rssi_valid = true;
        last_rendered_rssi = rssi_val;
        snprintf(stbuf_rssi, sizeof(stbuf_rssi), "%ddBm", rssi_val);
        lv_label_set_text_static(rssi_label, stbuf_rssi);
    }
}

/* ========== Screen Transition Functions ========== */

static void create_main_screen_widgets_on(lv_obj_t *parent) {
    static const char *const mod_badge_chars[4] = {"C", "A", "G", "S"};
    reset_main_screen_render_cache();

    /* ===== Top Bar (y=0..27) ===== */
    create_layer_name_widgets(parent);

    wpm_value_label = lv_label_create(parent);
    lv_obj_set_style_text_font(wpm_value_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(wpm_value_label, lv_color_hex(0xE5E7EB), 0);
    lv_label_set_text_static(wpm_value_label, stbuf_wpm);
    lv_obj_set_pos(wpm_value_label, KM_WPM_X, 6);

    transport_label = lv_label_create(parent);
    lv_obj_set_style_text_font(transport_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(transport_label, lv_color_white(), 0);
    lv_obj_set_style_text_align(transport_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_recolor(transport_label, true);
    lv_obj_align(transport_label, LV_ALIGN_TOP_RIGHT, -KM_BAR_PAD_X, 6);
    lv_label_set_text(transport_label, "#ffffff BLE 0#");

    scanner_bat_icon = lv_label_create(parent);
    lv_obj_set_style_text_font(scanner_bat_icon, &lv_font_montserrat_12, 0);
    lv_obj_set_pos(scanner_bat_icon, 216, 4);
    lv_label_set_text(scanner_bat_icon, LV_SYMBOL_BATTERY_3);
    lv_obj_set_style_text_color(scanner_bat_icon, lv_color_hex(0x7FFF00), 0);

    scanner_bat_pct = lv_label_create(parent);
    lv_obj_set_style_text_font(scanner_bat_pct, &lv_font_unscii_8, 0);
    lv_obj_set_pos(scanner_bat_pct, 238, 7);
    lv_label_set_text(scanner_bat_pct, "?");
    lv_obj_set_style_text_color(scanner_bat_pct, lv_color_hex(0x7FFF00), 0);

    if (!ds_battery_visible) {
        lv_obj_set_style_opa(scanner_bat_icon, 0, 0);
        lv_obj_set_style_opa(scanner_bat_pct, 0, 0);
    }

    top_divider = lv_obj_create(parent);
    lv_obj_remove_style_all(top_divider);
    lv_obj_set_size(top_divider, KM_SCREEN_W, 1);
    lv_obj_set_pos(top_divider, 0, 27);
    lv_obj_set_style_bg_color(top_divider, lv_color_hex(KM_DIVIDER_HEX), 0);
    lv_obj_set_style_bg_opa(top_divider, LV_OPA_COVER, 0);

    /* ===== Center: 38-Key Totem Map (y=31..194) ===== */
    create_keymap_grid(parent);

    /* ===== Bottom Bar (y=200..239) ===== */
    bottom_divider = lv_obj_create(parent);
    lv_obj_remove_style_all(bottom_divider);
    lv_obj_set_size(bottom_divider, KM_SCREEN_W, 1);
    lv_obj_set_pos(bottom_divider, 0, 200);
    lv_obj_set_style_bg_color(bottom_divider, lv_color_hex(KM_DIVIDER_HEX), 0);
    lv_obj_set_style_bg_opa(bottom_divider, LV_OPA_COVER, 0);

    for (int i = 0; i < MAX_KB_BATTERIES; i++) {
        int16_t sx = KM_BAR_PAD_X + i * KM_BAT_STEP_X2;

        kb_bat_bar[i] = lv_bar_create(parent);
        lv_obj_set_size(kb_bat_bar[i], KM_BAT_SLOT_W2, 4);
        lv_obj_set_pos(kb_bat_bar[i], sx, 226);
        lv_bar_set_range(kb_bat_bar[i], 0, 100);
        lv_bar_set_value(kb_bat_bar[i], 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(kb_bat_bar[i], lv_color_hex(0x202020), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(kb_bat_bar[i], 0, LV_PART_MAIN);
        lv_obj_set_style_radius(kb_bat_bar[i], 2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(kb_bat_bar[i], lv_color_hex(0x00CC66), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(kb_bat_bar[i], 0, LV_PART_INDICATOR);
        lv_obj_set_style_radius(kb_bat_bar[i], 2, LV_PART_INDICATOR);

        kb_bat_pct[i] = lv_label_create(parent);
        lv_obj_set_style_text_font(kb_bat_pct[i], &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(kb_bat_pct[i], lv_color_white(), 0);
        lv_obj_set_width(kb_bat_pct[i], KM_BAT_SLOT_W2);
        lv_obj_set_pos(kb_bat_pct[i], sx, 209);
        lv_label_set_text_static(kb_bat_pct[i], stbuf_kb_bat[i]);
        lv_obj_set_style_opa(kb_bat_pct[i], 0, 0);
    }

    for (int i = 0; i < 4; i++) {
        mod_badges[i] = lv_label_create(parent);
        lv_obj_set_style_text_font(mod_badges[i], &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(mod_badges[i], lv_color_hex(KM_MOD_INACTIVE_HEX), 0);
        lv_label_set_text_static(mod_badges[i], mod_badge_chars[i]);
        lv_obj_set_pos(mod_badges[i], KM_MOD_X0 + i * KM_MOD_STEP_X, 212);
    }

    device_name_label = lv_label_create(parent);
    lv_obj_set_style_text_font(device_name_label, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(device_name_label, lv_color_hex(KM_DEVNAME_HEX), 0);
    lv_obj_set_style_text_align(device_name_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text_static(device_name_label, cached_device_name);
    lv_obj_align(device_name_label, LV_ALIGN_TOP_RIGHT, -KM_BAR_PAD_X, 205);

    rssi_label = lv_label_create(parent);
    lv_obj_set_style_text_font(rssi_label, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(rssi_label, lv_color_hex(KM_RSSI_HEX), 0);
    lv_obj_set_style_text_align(rssi_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text_static(rssi_label, stbuf_rssi);
    lv_obj_align(rssi_label, LV_ALIGN_TOP_RIGHT, -KM_BAR_PAD_X, 221);
}

static void destroy_main_screen_widgets(void) {
    LOG_INF("Destroying main screen widgets...");

    if (rssi_label) { lv_obj_del(rssi_label); rssi_label = NULL; }
    if (device_name_label) { lv_obj_del(device_name_label); device_name_label = NULL; }
    for (int i = 0; i < 4; i++) {
        if (mod_badges[i]) { lv_obj_del(mod_badges[i]); mod_badges[i] = NULL; }
    }
    for (int i = 0; i < MAX_KB_BATTERIES; i++) {
        if (kb_bat_pct[i]) { lv_obj_del(kb_bat_pct[i]); kb_bat_pct[i] = NULL; }
        if (kb_bat_bar[i]) { lv_obj_del(kb_bat_bar[i]); kb_bat_bar[i] = NULL; }
    }
    if (bottom_divider) { lv_obj_del(bottom_divider); bottom_divider = NULL; }
    destroy_keymap_grid();
    if (top_divider) { lv_obj_del(top_divider); top_divider = NULL; }
    destroy_layer_name_widgets();
    if (transport_label) { lv_obj_del(transport_label); transport_label = NULL; }
    if (wpm_value_label) { lv_obj_del(wpm_value_label); wpm_value_label = NULL; }
    if (scanner_bat_pct) { lv_obj_del(scanner_bat_pct); scanner_bat_pct = NULL; }
    if (scanner_bat_icon) { lv_obj_del(scanner_bat_icon); scanner_bat_icon = NULL; }

    active_battery_count = 0;
    reset_main_screen_render_cache();
    LOG_INF("Main screen widgets destroyed");
}

static void create_main_screen_widgets(void) {
    if (!screen_obj) return;
    LOG_INF("Creating main screen widgets...");

    create_main_screen_widgets_on(screen_obj);

    /* Restore all cached values to newly created widgets */
    display_update_device_name(cached_device_name);
    display_update_scanner_battery(scanner_battery);
    display_update_wpm(wpm_value);
    display_update_connection(usb_ready, ble_connected, ble_bonded, ble_profile);
    update_layer_name_widgets(active_layer, cached_layer_name, false);
    display_update_modifiers(cached_modifiers);
    display_update_keyboard_battery_4(battery_values[0], battery_values[1], battery_values[2], battery_values[3]);
    display_update_signal(rssi, -1.0f);

    LOG_INF("Cached values restored");
}

/* ========== Display Settings Event Handlers ========== */

/**
 * Custom slider drag handler - inverts drag direction and detects swipes
 *
 * Due to 180° touch panel rotation, LVGL X decreases when user drags right.
 * This handler tracks the raw touch position and manually calculates the
 * slider value with inverted direction.
 *
 * Also detects vertical swipes and cancels slider drag to allow screen navigation.
 *
 * Events handled:
 * - LV_EVENT_PRESSED: Record initial state
 * - LV_EVENT_PRESSING: Update slider value or detect vertical swipe
 * - LV_EVENT_RELEASED: Clear state, restore value if cancelled
 */
static void ds_custom_slider_drag_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *slider = lv_event_get_target(e);

    /* LVGL delivers INDEV_RESET (pressed object deleted / indev reset)
     * or PRESS_LOST instead of RELEASED in some paths. Without handling
     * them ui_interaction_active would stay true forever, which makes
     * every later swipe and list update return early - a permanent UI
     * lockup. Treat both as a cancelled drag. */
    if (code == LV_EVENT_INDEV_RESET || code == LV_EVENT_PRESS_LOST) {
        slider_drag_state.active_slider = NULL;
        slider_drag_state.drag_cancelled = false;
        ui_interaction_active = false;
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t point;
    lv_indev_get_point(indev, &point);

    if (code == LV_EVENT_PRESSED) {
        /* Record initial state */
        slider_drag_state.active_slider = slider;
        slider_drag_state.start_x = point.x;
        slider_drag_state.start_y = point.y;
        slider_drag_state.start_value = lv_slider_get_value(slider);
        slider_drag_state.current_value = slider_drag_state.start_value;
        slider_drag_state.min_val = lv_slider_get_min_value(slider);
        slider_drag_state.max_val = lv_slider_get_max_value(slider);
        slider_drag_state.slider_width = lv_obj_get_width(slider);
        slider_drag_state.drag_cancelled = false;
        ui_interaction_active = true;
        LOG_DBG("Slider drag start: x=%d, y=%d, value=%d",
                (int)point.x, (int)point.y, (int)slider_drag_state.start_value);

    } else if (code == LV_EVENT_PRESSING) {
        if (slider_drag_state.active_slider != slider) return;
        if (slider_drag_state.drag_cancelled) return;  /* Already cancelled */

        /* Calculate deltas */
        int32_t delta_x = point.x - slider_drag_state.start_x;
        int32_t delta_y = point.y - slider_drag_state.start_y;
        int32_t abs_delta_x = (delta_x < 0) ? -delta_x : delta_x;
        int32_t abs_delta_y = (delta_y < 0) ? -delta_y : delta_y;

        /* Check for vertical swipe - if Y movement > threshold and > X movement */
        if (abs_delta_y > SLIDER_SWIPE_THRESHOLD && abs_delta_y > abs_delta_x * 2) {
            /* Cancel slider drag - restore original value */
            LOG_INF("Vertical swipe detected on slider - cancelling drag");
            lv_slider_set_value(slider, slider_drag_state.start_value, LV_ANIM_OFF);
            slider_drag_state.current_value = slider_drag_state.start_value;
            slider_drag_state.drag_cancelled = true;
            ui_interaction_active = false;  /* Allow swipe to be processed */
            return;
        }

        /* Horizontal drag - update slider value */
        /* Direct mapping - coordinate transform no longer inverts X axis */
        int32_t drag_delta = delta_x;

        /* Convert pixel delta to value delta */
        int32_t value_range = slider_drag_state.max_val - slider_drag_state.min_val;
        int32_t value_delta = (drag_delta * value_range) / slider_drag_state.slider_width;

        /* Calculate new value */
        int32_t new_value = slider_drag_state.start_value + value_delta;

        /* Clamp to range */
        if (new_value < slider_drag_state.min_val) new_value = slider_drag_state.min_val;
        if (new_value > slider_drag_state.max_val) new_value = slider_drag_state.max_val;

        /* Save the calculated value for RELEASED handler */
        slider_drag_state.current_value = new_value;

        /* Set slider value - this overrides LVGL's default handling */
        lv_slider_set_value(slider, new_value, LV_ANIM_OFF);

        /* Real-time label and value update while dragging */
        if (slider == ds_brightness_slider && ds_brightness_value) {
            /* Update brightness label */
            lv_label_set_text_fmt(ds_brightness_value, "%d%%", (int)new_value);
            /* Apply brightness in real-time for immediate visual feedback */
            set_pwm_brightness((uint8_t)new_value);
        } else if (slider == ds_layer_slider && ds_layer_value) {
            /* Update layer count label */
            lv_label_set_text_fmt(ds_layer_value, "%d", (int)new_value);
        }

    } else if (code == LV_EVENT_RELEASED) {
        if (slider_drag_state.active_slider == slider) {
            /* CRITICAL: Restore our calculated value because LVGL's default handler
             * already ran and set the wrong value based on inverted coordinates */
            lv_slider_set_value(slider, slider_drag_state.current_value, LV_ANIM_OFF);

            /* Clear active_slider BEFORE sending VALUE_CHANGED so the callback knows
             * this is our final event and not LVGL's spurious one */
            bool was_cancelled = slider_drag_state.drag_cancelled;
            slider_drag_state.active_slider = NULL;
            slider_drag_state.drag_cancelled = false;
            ui_interaction_active = false;

            if (!was_cancelled) {
                /* Trigger final value changed event with correct value */
                lv_obj_send_event(slider, LV_EVENT_VALUE_CHANGED, NULL);
                LOG_INF("Slider drag end: final_value=%d", (int)slider_drag_state.current_value);
            } else {
                LOG_DBG("Slider drag cancelled (swipe)");
            }
            return;
        }
        slider_drag_state.active_slider = NULL;
        slider_drag_state.drag_cancelled = false;
        ui_interaction_active = false;
    }
}

/* Auto brightness timer callback - reads sensor and updates brightness */
static void auto_brightness_timer_cb(lv_timer_t *timer) {
    ARG_UNUSED(timer);

    if (!ds_auto_brightness_enabled || !brightness_control_sensor_available()) {
        return;
    }

    uint16_t light_val = 0;
    int ret = brightness_control_read_sensor(&light_val);
    if (ret != 0) {
        LOG_DBG("Auto brightness: sensor read failed (%d)", ret);
        return;
    }

    /* Map light value to brightness percentage */
    uint8_t target_brightness = brightness_control_map_light_to_brightness(light_val);

    /* Apply brightness (PWM) */
    set_pwm_brightness(target_brightness);

    LOG_DBG("Auto brightness: light=%u -> brightness=%u%%", light_val, target_brightness);
}

/* Auto brightness switch handler */
static void ds_auto_switch_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED) return;

    lv_obj_t *sw = lv_event_get_target(e);
    bool checked = lv_obj_has_state(sw, LV_STATE_CHECKED);
    ds_auto_brightness_enabled = checked;
    display_settings_set_auto_brightness(checked);

    /* Enable/disable the brightness control module's auto mode */
    brightness_control_set_auto(checked);

    /* Start/stop auto brightness timer */
    if (checked && brightness_control_sensor_available()) {
        start_auto_brightness_timer();
    } else if (auto_brightness_timer) {
        lv_timer_del(auto_brightness_timer);
        auto_brightness_timer = NULL;
        LOG_INF("Auto brightness timer stopped");
    }

    /* Enable/disable manual slider based on auto state */
    if (ds_brightness_slider) {
        if (checked) {
            lv_obj_add_state(ds_brightness_slider, LV_STATE_DISABLED);
            lv_obj_set_style_opa(ds_brightness_slider, LV_OPA_50, 0);
        } else {
            lv_obj_clear_state(ds_brightness_slider, LV_STATE_DISABLED);
            lv_obj_set_style_opa(ds_brightness_slider, LV_OPA_COVER, 0);
            /* When disabling auto, apply manual brightness setting */
            set_pwm_brightness((uint8_t)ds_manual_brightness);
        }
    }
    LOG_INF("Auto brightness: %s (sensor: %s)", checked ? "ON" : "OFF",
            brightness_control_sensor_available() ? "available" : "unavailable");
}

/* Brightness slider handler - value is already correct from custom drag handler */
static void ds_brightness_slider_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED) return;

    lv_obj_t *slider = lv_event_get_target(e);

    /* Ignore VALUE_CHANGED from LVGL's default handler during custom drag.
     * Our RELEASED handler clears active_slider before sending the final event. */
    if (slider_drag_state.active_slider == slider) {
        LOG_DBG("Ignoring spurious VALUE_CHANGED during drag");
        return;
    }

    int value = lv_slider_get_value(slider);
    ds_manual_brightness = (uint8_t)value;
    display_settings_set_manual_brightness((uint8_t)value);

    /* Update value label */
    if (ds_brightness_value) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", value);
        lv_label_set_text(ds_brightness_value, buf);
    }

    /* Apply brightness to hardware (only if not in auto mode) */
    if (!ds_auto_brightness_enabled) {
        set_pwm_brightness((uint8_t)value);
    }
    LOG_INF("Brightness changed to %d%%", value);
}

/* Scanner battery switch handler */
static void ds_battery_switch_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED) return;

    lv_obj_t *sw = lv_event_get_target(e);
    ds_battery_visible = lv_obj_has_state(sw, LV_STATE_CHECKED);
    display_settings_set_battery_visible(ds_battery_visible);
    LOG_INF("Scanner battery widget: %s", ds_battery_visible ? "visible" : "hidden");

    /* Immediately update scanner battery widget visibility using cached value */
    display_update_scanner_battery(scanner_battery);
}

/* Layer slider handler - value is already correct from custom drag handler */
static void ds_layer_slider_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED) return;

    lv_obj_t *slider = lv_event_get_target(e);

    /* Ignore VALUE_CHANGED from LVGL's default handler during custom drag */
    if (slider_drag_state.active_slider == slider) {
        LOG_DBG("Ignoring spurious VALUE_CHANGED during drag");
        return;
    }

    int value = lv_slider_get_value(slider);
    ds_max_layers = (uint8_t)value;
    display_settings_set_max_layers((uint8_t)value);

    /* Update value label */
    if (ds_layer_value) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", value);
        lv_label_set_text(ds_layer_value, buf);
    }
    LOG_DBG("Max layers: %d", value);
}

/* Slide mode switch handler */
static void ds_slide_switch_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED) return;

    lv_obj_t *sw = lv_event_get_target(e);
    bool checked = lv_obj_has_state(sw, LV_STATE_CHECKED);
    ds_layer_slide_mode = checked;
    display_settings_set_layer_slide_mode(checked);

    LOG_INF("Layer slide mode: %s", checked ? "ON" : "OFF");

    /* Rebuild layer display on main screen if we have screen_obj */
    /* This will be handled when returning to main screen */
}

/* ========== System Settings Event Handlers ========== */

static void ss_bootloader_btn_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);

    /* Debug log for all events */
    if (code == LV_EVENT_PRESSED) {
        LOG_INF("Bootloader button: PRESSED");
    } else if (code == LV_EVENT_RELEASED) {
        LOG_INF("Bootloader button: RELEASED");
    }

    if (code == LV_EVENT_CLICKED || code == LV_EVENT_SHORT_CLICKED) {
        LOG_INF("Bootloader button ACTIVATED - entering bootloader mode");
        /* Use Zephyr 4.x RETENTION_BOOT_MODE API for bootloader entry */
        int ret = bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);
        if (ret < 0) {
            LOG_ERR("Failed to set bootloader mode: %d", ret);
            return;
        }
        LOG_INF("Bootmode set to BOOTLOADER - rebooting...");
        sys_reboot(SYS_REBOOT_WARM);
    }
}

static void ss_reset_btn_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);

    /* Debug log for all events */
    if (code == LV_EVENT_PRESSED) {
        LOG_INF("Reset button: PRESSED");
    } else if (code == LV_EVENT_RELEASED) {
        LOG_INF("Reset button: RELEASED");
    }

    if (code == LV_EVENT_CLICKED || code == LV_EVENT_SHORT_CLICKED) {
        LOG_INF("Reset button ACTIVATED - performing system reset");
        sys_reboot(SYS_REBOOT_WARM);
    }
}

/* ========== Display Settings Screen (NO CONTAINER) ========== */

static void destroy_display_settings_widgets(void) {
    LOG_INF("Destroying display settings widgets...");
    if (ds_nav_hint) { lv_obj_del(ds_nav_hint); ds_nav_hint = NULL; }
    if (ds_slide_switch) { lv_obj_del(ds_slide_switch); ds_slide_switch = NULL; }
    if (ds_slide_label) { lv_obj_del(ds_slide_label); ds_slide_label = NULL; }
    if (ds_layer_value) { lv_obj_del(ds_layer_value); ds_layer_value = NULL; }
    if (ds_layer_slider) { lv_obj_del(ds_layer_slider); ds_layer_slider = NULL; }
    if (ds_layer_label) { lv_obj_del(ds_layer_label); ds_layer_label = NULL; }
    if (ds_battery_switch) { lv_obj_del(ds_battery_switch); ds_battery_switch = NULL; }
    if (ds_battery_label) { lv_obj_del(ds_battery_label); ds_battery_label = NULL; }
    if (ds_brightness_value) { lv_obj_del(ds_brightness_value); ds_brightness_value = NULL; }
    if (ds_brightness_slider) { lv_obj_del(ds_brightness_slider); ds_brightness_slider = NULL; }
    if (ds_auto_switch) { lv_obj_del(ds_auto_switch); ds_auto_switch = NULL; }
    if (ds_auto_label) { lv_obj_del(ds_auto_label); ds_auto_label = NULL; }
    if (ds_brightness_label) { lv_obj_del(ds_brightness_label); ds_brightness_label = NULL; }
    if (ds_title_label) { lv_obj_del(ds_title_label); ds_title_label = NULL; }
    LOG_INF("Display settings widgets destroyed");
}

static void create_display_settings_widgets(void) {
    if (!screen_obj) return;
    LOG_INF("Creating display settings widgets (NO CONTAINER)...");

    int y_pos = 15;

    /* Title */
    ds_title_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_title_label, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(ds_title_label, lv_color_white(), 0);
    lv_label_set_text(ds_title_label, "Display Settings");
    lv_obj_align(ds_title_label, LV_ALIGN_TOP_MID, 0, y_pos);

    y_pos = 50;

    /* ===== Brightness Section ===== */
    ds_brightness_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_brightness_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ds_brightness_label, lv_color_white(), 0);
    lv_label_set_text(ds_brightness_label, "Brightness");
    lv_obj_set_pos(ds_brightness_label, 15, y_pos);

    /* Auto label */
    ds_auto_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_auto_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ds_auto_label, lv_color_hex(0xAAAAAA), 0);
    lv_label_set_text(ds_auto_label, "Auto");
    lv_obj_set_pos(ds_auto_label, 195, y_pos + 4);

    /* Auto switch (iOS style) */
    ds_auto_switch = lv_switch_create(screen_obj);
    lv_obj_set_size(ds_auto_switch, 50, 28);
    lv_obj_set_pos(ds_auto_switch, 230, y_pos);
    if (ds_auto_brightness_enabled) {
        lv_obj_add_state(ds_auto_switch, LV_STATE_CHECKED);
    }
    /* iOS-style switch styling */
    lv_obj_set_style_radius(ds_auto_switch, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ds_auto_switch, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ds_auto_switch, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ds_auto_switch, 14, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ds_auto_switch, lv_color_hex(0x34C759), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(ds_auto_switch, lv_color_hex(0x3A3A3C), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ds_auto_switch, LV_OPA_COVER, LV_PART_INDICATOR);  /* CRITICAL for visibility */
    lv_obj_set_style_radius(ds_auto_switch, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(ds_auto_switch, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(ds_auto_switch, LV_OPA_COVER, LV_PART_KNOB);  /* CRITICAL for visibility */
    lv_obj_set_style_pad_all(ds_auto_switch, -2, LV_PART_KNOB);
    lv_obj_set_style_border_width(ds_auto_switch, 0, LV_PART_MAIN);
    lv_obj_set_ext_click_area(ds_auto_switch, 15);  /* Extend tap area for easier touch */
    lv_obj_add_event_cb(ds_auto_switch, ds_auto_switch_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* Disable auto switch if sensor is not available */
    if (!brightness_control_sensor_available()) {
        lv_obj_add_state(ds_auto_switch, LV_STATE_DISABLED);
        lv_obj_set_style_opa(ds_auto_switch, LV_OPA_50, 0);
        lv_label_set_text(ds_auto_label, "Auto (No sensor)");
    }

    y_pos += 35;

    /* Brightness slider (iOS style) */
    ds_brightness_slider = lv_slider_create(screen_obj);
    lv_obj_set_size(ds_brightness_slider, 180, 6);
    lv_obj_set_pos(ds_brightness_slider, 15, y_pos + 8);
    lv_slider_set_range(ds_brightness_slider, 1, 100);
    lv_slider_set_value(ds_brightness_slider, ds_manual_brightness, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(ds_brightness_slider, 20);
    /* iOS-style slider styling */
    lv_obj_set_style_radius(ds_brightness_slider, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ds_brightness_slider, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ds_brightness_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ds_brightness_slider, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ds_brightness_slider, lv_color_hex(0x007AFF), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ds_brightness_slider, LV_OPA_COVER, LV_PART_INDICATOR);  /* CRITICAL for visibility */
    lv_obj_set_style_radius(ds_brightness_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(ds_brightness_slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(ds_brightness_slider, LV_OPA_COVER, LV_PART_KNOB);  /* CRITICAL for visibility */
    lv_obj_set_style_pad_all(ds_brightness_slider, 8, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(ds_brightness_slider, 4, LV_PART_KNOB);
    lv_obj_set_style_shadow_color(ds_brightness_slider, lv_color_black(), LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(ds_brightness_slider, LV_OPA_30, LV_PART_KNOB);
    if (ds_auto_brightness_enabled) {
        lv_obj_add_state(ds_brightness_slider, LV_STATE_DISABLED);
        lv_obj_set_style_opa(ds_brightness_slider, LV_OPA_50, 0);
    }
    lv_obj_add_event_cb(ds_brightness_slider, ds_brightness_slider_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    /* Custom drag handler for inverted X coordinate */
    lv_obj_add_event_cb(ds_brightness_slider, ds_custom_slider_drag_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(ds_brightness_slider, ds_custom_slider_drag_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(ds_brightness_slider, ds_custom_slider_drag_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(ds_brightness_slider, ds_custom_slider_drag_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(ds_brightness_slider, ds_custom_slider_drag_cb, LV_EVENT_INDEV_RESET, NULL);

    /* Brightness value label */
    ds_brightness_value = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_brightness_value, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ds_brightness_value, lv_color_hex(0x007AFF), 0);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", ds_manual_brightness);
    lv_label_set_text(ds_brightness_value, buf);
    lv_obj_set_pos(ds_brightness_value, 230, y_pos);

    y_pos += 30;  /* Compact spacing */

    /* ===== Battery Section ===== */
    ds_battery_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_battery_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ds_battery_label, lv_color_white(), 0);
    lv_label_set_text(ds_battery_label, "Scanner Battery");
    lv_obj_set_pos(ds_battery_label, 15, y_pos);

    /* Battery switch */
    ds_battery_switch = lv_switch_create(screen_obj);
    lv_obj_set_size(ds_battery_switch, 50, 28);
    lv_obj_set_pos(ds_battery_switch, 230, y_pos - 3);
    if (ds_battery_visible) {
        lv_obj_add_state(ds_battery_switch, LV_STATE_CHECKED);
    }
    /* Same iOS styling */
    lv_obj_set_style_radius(ds_battery_switch, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ds_battery_switch, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ds_battery_switch, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ds_battery_switch, 14, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ds_battery_switch, lv_color_hex(0x34C759), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(ds_battery_switch, lv_color_hex(0x3A3A3C), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ds_battery_switch, LV_OPA_COVER, LV_PART_INDICATOR);  /* CRITICAL for visibility */
    lv_obj_set_style_radius(ds_battery_switch, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(ds_battery_switch, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(ds_battery_switch, LV_OPA_COVER, LV_PART_KNOB);  /* CRITICAL for visibility */
    lv_obj_set_style_pad_all(ds_battery_switch, -2, LV_PART_KNOB);
    lv_obj_set_style_border_width(ds_battery_switch, 0, LV_PART_MAIN);
    lv_obj_set_ext_click_area(ds_battery_switch, 15);  /* Extend tap area for easier touch */
    lv_obj_add_event_cb(ds_battery_switch, ds_battery_switch_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    y_pos += 35;  /* Slightly more space before Max Layers */

    /* ===== Max Layers Section ===== */
    ds_layer_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_layer_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ds_layer_label, lv_color_white(), 0);
    lv_label_set_text(ds_layer_label, "Max Layers");
    lv_obj_set_pos(ds_layer_label, 15, y_pos);

    /* Slide label and switch (same row as Max Layers, like Auto is on Brightness row) */
    ds_slide_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_slide_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ds_slide_label, lv_color_hex(0xAAAAAA), 0);
    lv_label_set_text(ds_slide_label, "Slide");
    lv_obj_set_pos(ds_slide_label, 195, y_pos + 4);  /* Same x as Auto label */

    ds_slide_switch = lv_switch_create(screen_obj);
    lv_obj_set_size(ds_slide_switch, 50, 28);  /* Same size as Auto switch */
    lv_obj_set_pos(ds_slide_switch, 230, y_pos);  /* Same x as Auto switch */
    if (ds_layer_slide_mode) {
        lv_obj_add_state(ds_slide_switch, LV_STATE_CHECKED);
    }
    /* iOS-style switch styling (same as Auto) */
    lv_obj_set_style_radius(ds_slide_switch, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ds_slide_switch, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ds_slide_switch, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ds_slide_switch, 14, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ds_slide_switch, lv_color_hex(0x34C759), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(ds_slide_switch, lv_color_hex(0x3A3A3C), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ds_slide_switch, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(ds_slide_switch, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(ds_slide_switch, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(ds_slide_switch, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_pad_all(ds_slide_switch, -2, LV_PART_KNOB);
    lv_obj_set_style_border_width(ds_slide_switch, 0, LV_PART_MAIN);
    lv_obj_set_ext_click_area(ds_slide_switch, 15);  /* Same as Auto */
    lv_obj_add_event_cb(ds_slide_switch, ds_slide_switch_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    y_pos += 35;  /* Space between Max Layers label and slider */

    /* Layer slider */
    ds_layer_slider = lv_slider_create(screen_obj);
    lv_obj_set_size(ds_layer_slider, 180, 6);
    lv_obj_set_pos(ds_layer_slider, 15, y_pos + 8);
    lv_slider_set_range(ds_layer_slider, 4, 10);
    lv_slider_set_value(ds_layer_slider, ds_max_layers, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(ds_layer_slider, 20);
    /* Same iOS styling */
    lv_obj_set_style_radius(ds_layer_slider, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ds_layer_slider, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ds_layer_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ds_layer_slider, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ds_layer_slider, lv_color_hex(0x007AFF), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ds_layer_slider, LV_OPA_COVER, LV_PART_INDICATOR);  /* CRITICAL for visibility */
    lv_obj_set_style_radius(ds_layer_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(ds_layer_slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(ds_layer_slider, LV_OPA_COVER, LV_PART_KNOB);  /* CRITICAL for visibility */
    lv_obj_set_style_pad_all(ds_layer_slider, 8, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(ds_layer_slider, 4, LV_PART_KNOB);
    lv_obj_set_style_shadow_color(ds_layer_slider, lv_color_black(), LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(ds_layer_slider, LV_OPA_30, LV_PART_KNOB);
    lv_obj_add_event_cb(ds_layer_slider, ds_layer_slider_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    /* Custom drag handler for inverted X coordinate */
    lv_obj_add_event_cb(ds_layer_slider, ds_custom_slider_drag_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(ds_layer_slider, ds_custom_slider_drag_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(ds_layer_slider, ds_custom_slider_drag_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(ds_layer_slider, ds_custom_slider_drag_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(ds_layer_slider, ds_custom_slider_drag_cb, LV_EVENT_INDEV_RESET, NULL);

    /* Layer value label (aligned with Brightness value at x=230) */
    ds_layer_value = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_layer_value, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ds_layer_value, lv_color_hex(0x007AFF), 0);
    snprintf(buf, sizeof(buf), "%d", ds_max_layers);
    lv_label_set_text(ds_layer_value, buf);
    lv_obj_set_pos(ds_layer_value, 230, y_pos);

    /* Navigation hint */
    ds_nav_hint = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ds_nav_hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ds_nav_hint, lv_color_hex(0x808080), 0);
    lv_label_set_text(ds_nav_hint, LV_SYMBOL_UP " Main");
    lv_obj_align(ds_nav_hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    LOG_INF("Display settings widgets created");
}

/* ========== System Settings Screen (NO CONTAINER) ========== */

static void destroy_system_settings_widgets(void) {
    LOG_INF("Destroying system settings widgets...");
    if (ss_nav_hint) { lv_obj_del(ss_nav_hint); ss_nav_hint = NULL; }
    if (ss_reset_btn) { lv_obj_del(ss_reset_btn); ss_reset_btn = NULL; }
    if (ss_bootloader_btn) { lv_obj_del(ss_bootloader_btn); ss_bootloader_btn = NULL; }
    if (ss_kb_version_label) { lv_obj_del(ss_kb_version_label); ss_kb_version_label = NULL; }
    if (ss_version_label) { lv_obj_del(ss_version_label); ss_version_label = NULL; }
    if (ss_title_label) { lv_obj_del(ss_title_label); ss_title_label = NULL; }
    LOG_INF("System settings widgets destroyed");
}

static void create_system_settings_widgets(void) {
    if (!screen_obj) return;
    LOG_INF("Creating system settings widgets (NO CONTAINER)...");

    /* Title */
    ss_title_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ss_title_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(ss_title_label, lv_color_white(), 0);
    lv_label_set_text(ss_title_label, "Quick Actions");
    lv_obj_align(ss_title_label, LV_ALIGN_TOP_MID, 0, 20);

    /* Scanner version label */
    ss_version_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ss_version_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ss_version_label, lv_color_hex(0x808080), 0);
#ifdef PROSPECTOR_GIT_VERSION
    lv_label_set_text(ss_version_label, "Scanner " PROSPECTOR_GIT_VERSION);
#else
    lv_label_set_text(ss_version_label, "Scanner v" PROSPECTOR_VERSION_STRING);
#endif
    lv_obj_align(ss_version_label, LV_ALIGN_TOP_MID, 0, 48);

    /* Keyboard version label - shows connected keyboard's firmware version */
    ss_kb_version_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ss_kb_version_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ss_kb_version_label, lv_color_hex(0x606060), 0);
    {
        static char kb_ver_buf[64];
        uint8_t kb_maj, kb_min, kb_pat;
        bool kb_dev;
        char kb_name[MAX_NAME_LEN];
        if (scanner_get_kb_version(&kb_maj, &kb_min, &kb_pat, &kb_dev, kb_name, sizeof(kb_name))) {
            if (kb_maj == 0) {
                /* Legacy protocol (version=0x01): major decodes as 0, which never existed */
                snprintf(kb_ver_buf, sizeof(kb_ver_buf), "KB: %s (< v2.2)", kb_name);
            } else {
                snprintf(kb_ver_buf, sizeof(kb_ver_buf), "KB: %s v%d.%d.%d%s",
                         kb_name, kb_maj, kb_min, kb_pat, kb_dev ? "-dev" : "");
            }
        } else {
            snprintf(kb_ver_buf, sizeof(kb_ver_buf), "KB: not connected");
        }
        lv_label_set_text(ss_kb_version_label, kb_ver_buf);
    }
    lv_obj_align(ss_kb_version_label, LV_ALIGN_TOP_MID, 0, 65);

    /* Bootloader button (blue) - compact for version info space */
    ss_bootloader_btn = lv_btn_create(screen_obj);
    lv_obj_set_size(ss_bootloader_btn, 200, 50);
    lv_obj_align(ss_bootloader_btn, LV_ALIGN_CENTER, 0, -10);
    lv_obj_set_style_bg_color(ss_bootloader_btn, lv_color_hex(0x4A90E2), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ss_bootloader_btn, lv_color_hex(0x357ABD), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(ss_bootloader_btn, LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ss_bootloader_btn, 2, LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(ss_bootloader_btn, lv_color_hex(0x6AAFF0), LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(ss_bootloader_btn, LV_OPA_50, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ss_bootloader_btn, 8, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ss_bootloader_btn, 10, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(ss_bootloader_btn, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(ss_bootloader_btn, LV_OPA_30, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ss_bootloader_btn, 5, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_opa(ss_bootloader_btn, LV_OPA_50, LV_STATE_PRESSED);
    lv_obj_add_event_cb(ss_bootloader_btn, ss_bootloader_btn_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *bl_label = lv_label_create(ss_bootloader_btn);
    lv_label_set_text(bl_label, "Enter Bootloader");
    lv_obj_set_style_text_font(bl_label, &lv_font_montserrat_16, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(bl_label, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_center(bl_label);

    /* Reset button (red) - compact for version info space */
    ss_reset_btn = lv_btn_create(screen_obj);
    lv_obj_set_size(ss_reset_btn, 200, 50);
    lv_obj_align(ss_reset_btn, LV_ALIGN_CENTER, 0, 50);
    lv_obj_set_style_bg_color(ss_reset_btn, lv_color_hex(0xE24A4A), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ss_reset_btn, lv_color_hex(0xC93A3A), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(ss_reset_btn, LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ss_reset_btn, 2, LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(ss_reset_btn, lv_color_hex(0xF06A6A), LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(ss_reset_btn, LV_OPA_50, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ss_reset_btn, 8, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ss_reset_btn, 10, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_color(ss_reset_btn, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_opa(ss_reset_btn, LV_OPA_30, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ss_reset_btn, 5, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_opa(ss_reset_btn, LV_OPA_50, LV_STATE_PRESSED);
    lv_obj_add_event_cb(ss_reset_btn, ss_reset_btn_event_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *rst_label = lv_label_create(ss_reset_btn);
    lv_label_set_text(rst_label, "System Reset");
    lv_obj_set_style_text_font(rst_label, &lv_font_montserrat_16, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(rst_label, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_center(rst_label);

    /* Navigation hint */
    ss_nav_hint = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ss_nav_hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ss_nav_hint, lv_color_hex(0x808080), 0);
    lv_label_set_text(ss_nav_hint, LV_SYMBOL_LEFT " Main");
    lv_obj_align(ss_nav_hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    LOG_INF("System settings widgets created");
}

/* ========== Keyboard Select Screen Functions ========== */

/* External functions from scanner_core.c */
extern int scanner_get_selected_keyboard(void);
extern int scanner_set_selected_keyboard(int index);

/* RSSI helper functions (same as original keyboard_list_widget.c) */
static uint8_t ks_rssi_to_bars(int8_t rssi) {
    if (rssi >= -50) return 5;  /* Excellent */
    if (rssi >= -60) return 4;  /* Good */
    if (rssi >= -70) return 3;  /* Fair */
    if (rssi >= -80) return 2;  /* Weak */
    if (rssi >= -90) return 1;  /* Very weak */
    return 0;                   /* No signal */
}

static lv_color_t ks_get_rssi_color(uint8_t bars) {
    if (bars >= 5) return lv_color_hex(0x00CC66);  /* Green */
    if (bars >= 4) return lv_color_hex(0x66CC00);  /* Light green */
    if (bars >= 3) return lv_color_hex(0xFFCC00);  /* Yellow */
    if (bars >= 2) return lv_color_hex(0xFF8800);  /* Orange */
    if (bars >= 1) return lv_color_hex(0xFF3333);  /* Red */
    return lv_color_hex(0x606060);                 /* Gray */
}

/* Keyboard entry click handler */
static void ks_entry_click_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_CLICKED) return;

    int keyboard_index = (int)(intptr_t)lv_event_get_user_data(e);
    LOG_INF("Keyboard selected: index=%d", keyboard_index);

    ks_selected_keyboard = keyboard_index;

    /* Update scanner_core.c to display this keyboard on main screen */
    if (scanner_set_selected_keyboard(keyboard_index) != 0) {
        /* Core was busy: keep UI and core consistent by not pretending
         * the selection changed. The user simply taps again. */
        LOG_WRN("Keyboard %d selection not applied (core busy) - tap again", keyboard_index);
        ks_selected_keyboard = -1;
        return;
    }

    /* Update visual state for all entries */
    for (int i = 0; i < ks_entry_count; i++) {
        struct ks_keyboard_entry *entry = &ks_entries[i];
        if (!entry->container) continue;

        bool is_selected = (entry->keyboard_index == ks_selected_keyboard);
        if (is_selected) {
            lv_obj_set_style_bg_color(entry->container, lv_color_hex(0x2A4A6A), 0);
            lv_obj_set_style_border_color(entry->container, lv_color_hex(0x4A90E2), 0);
            lv_obj_set_style_border_width(entry->container, 2, 0);
        } else {
            lv_obj_set_style_bg_color(entry->container, lv_color_hex(0x1A1A1A), 0);
            lv_obj_set_style_border_color(entry->container, lv_color_hex(0x303030), 0);
            lv_obj_set_style_border_width(entry->container, 1, 0);
        }
    }
}

/* Forward declaration for badge tap callback */
static void ks_badge_tap_cb(lv_event_t *e);

/* Create a single keyboard entry at absolute position */
static void ks_create_entry(int entry_idx, int y_pos, int keyboard_index,
                            const char *name, int8_t rssi, uint8_t channel) {
    if (entry_idx >= KS_MAX_KEYBOARDS) return;

    struct ks_keyboard_entry *entry = &ks_entries[entry_idx];
    entry->keyboard_index = keyboard_index;

    /* Clickable container - absolute position */
    entry->container = lv_obj_create(screen_obj);
    lv_obj_set_size(entry->container, 250, 32);
    lv_obj_set_pos(entry->container, 15, y_pos);
    lv_obj_set_style_bg_color(entry->container, lv_color_hex(0x1A1A1A), 0);
    lv_obj_set_style_bg_opa(entry->container, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(entry->container, 1, 0);
    lv_obj_set_style_border_color(entry->container, lv_color_hex(0x303030), 0);
    lv_obj_set_style_radius(entry->container, 6, 0);
    lv_obj_set_style_pad_all(entry->container, 0, 0);
    lv_obj_add_flag(entry->container, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(entry->container, ks_entry_click_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)keyboard_index);

    /* Apply selection styling if this is selected */
    if (keyboard_index == ks_selected_keyboard) {
        lv_obj_set_style_bg_color(entry->container, lv_color_hex(0x2A4A6A), 0);
        lv_obj_set_style_border_color(entry->container, lv_color_hex(0x4A90E2), 0);
        lv_obj_set_style_border_width(entry->container, 2, 0);
    }

    /* Channel badge (only shown when scanner channel is "All") */
    entry->channel_badge = lv_obj_create(entry->container);
    lv_obj_set_size(entry->channel_badge, 20, 18);
    lv_obj_align(entry->channel_badge, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_set_style_bg_color(entry->channel_badge, get_channel_color(channel), 0);
    lv_obj_set_style_bg_opa(entry->channel_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(entry->channel_badge, 4, 0);
    lv_obj_set_style_border_width(entry->channel_badge, 0, 0);
    lv_obj_set_style_pad_all(entry->channel_badge, 0, 0);

    lv_obj_t *ch_label = lv_label_create(entry->channel_badge);
    char ch_buf[4];
    snprintf(ch_buf, sizeof(ch_buf), "%d", channel);
    lv_label_set_text(ch_label, ch_buf);
    lv_obj_set_style_text_color(ch_label, lv_color_hex(0x000000), 0);  /* Dark text */
    lv_obj_set_style_text_font(ch_label, &lv_font_montserrat_12, 0);
    lv_obj_center(ch_label);

    /* Make badge clickable to filter by this channel */
    lv_obj_add_flag(entry->channel_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(entry->channel_badge, ks_badge_tap_cb,
                       LV_EVENT_CLICKED, (void *)(intptr_t)channel);

    /* Always show channel badge (including ch0 = broadcast) */
    /* Offset to make room for badge */
    int left_offset = 30;

    /* RSSI bar - absolute position within container */
    entry->rssi_bar = lv_bar_create(entry->container);
    lv_obj_set_size(entry->rssi_bar, 30, 8);
    lv_bar_set_range(entry->rssi_bar, 0, 5);
    uint8_t bars = ks_rssi_to_bars(rssi);
    lv_bar_set_value(entry->rssi_bar, bars, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(entry->rssi_bar, lv_color_hex(0x202020), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(entry->rssi_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(entry->rssi_bar, ks_get_rssi_color(bars), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(entry->rssi_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(entry->rssi_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(entry->rssi_bar, 2, LV_PART_INDICATOR);
    lv_obj_align(entry->rssi_bar, LV_ALIGN_LEFT_MID, left_offset, 0);

    /* RSSI label */
    entry->rssi_label = lv_label_create(entry->container);
    char rssi_buf[16];
    snprintf(rssi_buf, sizeof(rssi_buf), "%ddBm", rssi);
    lv_label_set_text(entry->rssi_label, rssi_buf);
    lv_obj_set_style_text_color(entry->rssi_label, lv_color_hex(0xA0A0A0), 0);
    lv_obj_set_style_text_font(entry->rssi_label, &lv_font_montserrat_12, 0);
    lv_obj_align(entry->rssi_label, LV_ALIGN_LEFT_MID, left_offset + 34, 0);

    /* Keyboard name */
    entry->name_label = lv_label_create(entry->container);
    lv_label_set_text(entry->name_label, name);
    lv_obj_set_style_text_color(entry->name_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(entry->name_label, &lv_font_montserrat_16, 0);
    lv_obj_align(entry->name_label, LV_ALIGN_LEFT_MID, left_offset + 92, 0);

    LOG_DBG("Created keyboard entry %d: %s (rssi=%d, ch=%d)", entry_idx, name, rssi, channel);
}

/* Destroy a single keyboard entry */
static void ks_destroy_entry(struct ks_keyboard_entry *entry) {
    if (entry->container) {
        lv_obj_del(entry->container);  /* Deletes all children too */
        entry->container = NULL;
    }
    entry->rssi_bar = NULL;
    entry->rssi_label = NULL;
    entry->name_label = NULL;
    entry->channel_badge = NULL;
    entry->keyboard_index = -1;
}

/* ========== Channel Selector Helpers ========== */

/*
 * Channel values:
 *   0-9  = Specific channel filter (only show keyboards on that channel)
 *   10   = "All" - show all keyboards regardless of channel
 *
 * This design handles backwards compatibility:
 *   - Old keyboards broadcast on ch0 by default
 *   - When scanner is set to ch1-9, old keyboards (ch0) are filtered out
 *   - When scanner is set to "All" (10), everything is shown
 */
#define CHANNEL_ALL 10
#define CHANNEL_MAX 10  /* 0-9 = specific channels, 10 = All */

/* Forward declaration */
static void ks_update_entries(void);

static void ks_update_channel_display(void) {
    if (!ks_channel_value || !ks_channel_container) return;

    uint8_t ch = scanner_get_runtime_channel();
    if (ch == CHANNEL_ALL) {
        lv_label_set_text(ks_channel_value, "All");
        lv_obj_set_style_bg_color(ks_channel_container, lv_color_hex(0x4A90E2), LV_STATE_DEFAULT);  /* Blue for All */
        lv_obj_set_style_text_color(ks_channel_value, lv_color_hex(0x000000), 0);    /* Dark text */
    } else {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", ch);
        lv_label_set_text(ks_channel_value, buf);
        lv_obj_set_style_bg_color(ks_channel_container, get_channel_color(ch), LV_STATE_DEFAULT);
        lv_obj_set_style_text_color(ks_channel_value, lv_color_hex(0x000000), 0);    /* Dark text */
    }
}

/* Change channel and update UI */
static void ks_channel_change(uint8_t new_channel) {
    if (new_channel > CHANNEL_MAX) new_channel = 0;
    scanner_set_runtime_channel(new_channel);
    ks_update_channel_display();
    ks_update_entries();  /* Refresh list immediately */
    LOG_INF("Channel changed to %d", new_channel);
}

/* Increment/decrement channel (for swipe gestures) */
static void ks_channel_increment(void) {
    uint8_t ch = scanner_get_runtime_channel();
    ch = (ch < CHANNEL_MAX) ? ch + 1 : 0;
    ks_channel_change(ch);
}

static void ks_channel_decrement(void) {
    uint8_t ch = scanner_get_runtime_channel();
    ch = (ch > 0) ? ch - 1 : CHANNEL_MAX;
    ks_channel_change(ch);
}

/* Close channel popup */
static void ks_close_channel_popup(void) {
    if (ks_channel_popup) {
        lv_obj_del(ks_channel_popup);
        ks_channel_popup = NULL;
        for (int i = 0; i <= CHANNEL_MAX; i++) {
            ks_channel_popup_btns[i] = NULL;
        }
    }
}

/* Channel popup button callback */
static void ks_channel_popup_btn_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;

    intptr_t channel = (intptr_t)lv_event_get_user_data(e);
    ks_close_channel_popup();
    ks_channel_change((uint8_t)channel);
}

/* Show channel popup */
static void ks_show_channel_popup(void) {
    if (ks_channel_popup) {
        ks_close_channel_popup();
        return;  /* Toggle off if already showing */
    }

    /* Create popup background (semi-transparent overlay) */
    ks_channel_popup = lv_obj_create(screen_obj);
    lv_obj_set_size(ks_channel_popup, 210, 200);  /* 4 rows of badges + title, centered */
    lv_obj_align(ks_channel_popup, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(ks_channel_popup, lv_color_hex(0x1A1A1A), 0);
    lv_obj_set_style_bg_opa(ks_channel_popup, LV_OPA_90, 0);
    lv_obj_set_style_radius(ks_channel_popup, 12, 0);
    lv_obj_set_style_border_color(ks_channel_popup, lv_color_hex(0x404040), 0);
    lv_obj_set_style_border_width(ks_channel_popup, 2, 0);
    lv_obj_set_style_pad_all(ks_channel_popup, 10, 0);
    lv_obj_clear_flag(ks_channel_popup, LV_OBJ_FLAG_SCROLLABLE);

    /* Title */
    lv_obj_t *title = lv_label_create(ks_channel_popup);
    lv_label_set_text(title, "Channel Select");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

    uint8_t current_ch = scanner_get_runtime_channel();

    /*
     * Badge-style layout:
     *   Row 0: [  All  ] [0]
     *   Row 1: [1] [2] [3]
     *   Row 2: [4] [5] [6]
     *   Row 3: [7] [8] [9]
     */
    #define BADGE_W 48
    #define BADGE_H 28
    #define BADGE_GAP_X 6
    #define BADGE_GAP_Y 6
    #define BADGE_START_Y 35

    /* Calculate centering for 3-column layout (popup 210px wide, padding 10 each side = 190 inner) */
    int total_width = 3 * BADGE_W + 2 * BADGE_GAP_X;  /* 156px */
    int start_x = (210 - 20 - total_width) / 2;  /* (190 - 156) / 2 = 17 */

    /* Row 0: "All" (2 col width) + "0" (1 col) */
    int all_width = 2 * BADGE_W + BADGE_GAP_X;

    ks_channel_popup_btns[CHANNEL_ALL] = lv_btn_create(ks_channel_popup);
    lv_obj_set_size(ks_channel_popup_btns[CHANNEL_ALL], all_width, BADGE_H);
    lv_obj_align(ks_channel_popup_btns[CHANNEL_ALL], LV_ALIGN_TOP_LEFT, start_x, BADGE_START_Y);
    lv_obj_set_style_bg_color(ks_channel_popup_btns[CHANNEL_ALL], lv_color_hex(0x4A90E2), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ks_channel_popup_btns[CHANNEL_ALL], LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ks_channel_popup_btns[CHANNEL_ALL], 6, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ks_channel_popup_btns[CHANNEL_ALL], 0, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ks_channel_popup_btns[CHANNEL_ALL], 0, LV_STATE_DEFAULT);
    if (current_ch == CHANNEL_ALL) {
        lv_obj_set_style_border_color(ks_channel_popup_btns[CHANNEL_ALL], lv_color_white(), LV_STATE_DEFAULT);
        lv_obj_set_style_border_width(ks_channel_popup_btns[CHANNEL_ALL], 2, LV_STATE_DEFAULT);
    }
    lv_obj_t *all_lbl = lv_label_create(ks_channel_popup_btns[CHANNEL_ALL]);
    lv_label_set_text(all_lbl, "All");
    lv_obj_set_style_text_color(all_lbl, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_font(all_lbl, &lv_font_montserrat_12, 0);
    lv_obj_center(all_lbl);
    lv_obj_add_event_cb(ks_channel_popup_btns[CHANNEL_ALL], ks_channel_popup_btn_cb,
                       LV_EVENT_CLICKED, (void *)(intptr_t)CHANNEL_ALL);

    /* "0" badge on same row as "All" */
    ks_channel_popup_btns[0] = lv_btn_create(ks_channel_popup);
    lv_obj_set_size(ks_channel_popup_btns[0], BADGE_W, BADGE_H);
    lv_obj_align(ks_channel_popup_btns[0], LV_ALIGN_TOP_LEFT,
                 start_x + all_width + BADGE_GAP_X, BADGE_START_Y);
    lv_obj_set_style_bg_color(ks_channel_popup_btns[0], get_channel_color(0), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ks_channel_popup_btns[0], LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ks_channel_popup_btns[0], 6, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ks_channel_popup_btns[0], 0, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(ks_channel_popup_btns[0], 0, LV_STATE_DEFAULT);
    if (current_ch == 0) {
        lv_obj_set_style_border_color(ks_channel_popup_btns[0], lv_color_white(), LV_STATE_DEFAULT);
        lv_obj_set_style_border_width(ks_channel_popup_btns[0], 2, LV_STATE_DEFAULT);
    }
    lv_obj_t *lbl0 = lv_label_create(ks_channel_popup_btns[0]);
    lv_label_set_text(lbl0, "0");
    lv_obj_set_style_text_color(lbl0, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_font(lbl0, &lv_font_montserrat_12, 0);
    lv_obj_center(lbl0);
    lv_obj_add_event_cb(ks_channel_popup_btns[0], ks_channel_popup_btn_cb,
                       LV_EVENT_CLICKED, (void *)(intptr_t)0);

    /* Channels 1-9 in 3-column grid (rows 1-3) */
    for (int i = 1; i <= 9; i++) {
        int idx = i - 1;  /* 0-based index for grid positioning */
        int row = idx / 3;
        int col = idx % 3;
        int y_offset = BADGE_START_Y + BADGE_H + BADGE_GAP_Y + row * (BADGE_H + BADGE_GAP_Y);
        int x_offset = start_x + col * (BADGE_W + BADGE_GAP_X);

        ks_channel_popup_btns[i] = lv_btn_create(ks_channel_popup);
        lv_obj_set_size(ks_channel_popup_btns[i], BADGE_W, BADGE_H);
        lv_obj_align(ks_channel_popup_btns[i], LV_ALIGN_TOP_LEFT, x_offset, y_offset);

        lv_obj_set_style_bg_color(ks_channel_popup_btns[i], get_channel_color(i), LV_STATE_DEFAULT);
        lv_obj_set_style_bg_opa(ks_channel_popup_btns[i], LV_OPA_COVER, LV_STATE_DEFAULT);
        lv_obj_set_style_radius(ks_channel_popup_btns[i], 6, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_all(ks_channel_popup_btns[i], 0, LV_STATE_DEFAULT);
        lv_obj_set_style_shadow_width(ks_channel_popup_btns[i], 0, LV_STATE_DEFAULT);

        if (i == current_ch) {
            lv_obj_set_style_border_color(ks_channel_popup_btns[i], lv_color_white(), LV_STATE_DEFAULT);
            lv_obj_set_style_border_width(ks_channel_popup_btns[i], 2, LV_STATE_DEFAULT);
        }

        lv_obj_t *lbl = lv_label_create(ks_channel_popup_btns[i]);
        char buf[4];
        snprintf(buf, sizeof(buf), "%d", i);
        lv_label_set_text(lbl, buf);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x000000), 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
        lv_obj_center(lbl);

        lv_obj_add_event_cb(ks_channel_popup_btns[i], ks_channel_popup_btn_cb,
                           LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }

    #undef BADGE_W
    #undef BADGE_H
    #undef BADGE_GAP_X
    #undef BADGE_GAP_Y
    #undef BADGE_START_Y
}

/* Callback when channel display is tapped */
static void ks_channel_display_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ks_show_channel_popup();
}

/* Callback when a keyboard's channel badge is tapped */
static void ks_badge_tap_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;

    intptr_t channel = (intptr_t)lv_event_get_user_data(e);
    ks_channel_change((uint8_t)channel);
}

/* Update keyboard entries with current scanner data */
static void ks_update_entries(void) {
    /* Count active keyboards (with channel filtering) */
    int active_keyboards[KS_MAX_KEYBOARDS];
    int active_count = 0;

    uint8_t scanner_ch = scanner_get_runtime_channel();

    struct zmk_keyboard_status kbd;
    for (int i = 0; i < CONFIG_PROSPECTOR_MAX_KEYBOARDS && active_count < KS_MAX_KEYBOARDS; i++) {
        if (!zmk_status_scanner_copy_keyboard(i, &kbd)) continue;

        /* Channel filtering:
         *   scanner_ch = CHANNEL_ALL (10): Show all keyboards
         *   scanner_ch = 0-9: Only show keyboards with matching channel
         */
        if (scanner_ch != CHANNEL_ALL && kbd.data.channel != scanner_ch) {
            continue;  /* Skip keyboards that don't match filter */
        }

        active_keyboards[active_count++] = i;
    }

    /* Auto-select first keyboard if none selected */
    if (ks_selected_keyboard < 0 && active_count > 0) {
        ks_selected_keyboard = active_keyboards[0];
        LOG_INF("Auto-selected keyboard index %d", ks_selected_keyboard);
    }

    /* Check if selected keyboard is still active */
    if (ks_selected_keyboard >= 0 && active_count > 0) {
        bool found = false;
        for (int i = 0; i < active_count; i++) {
            if (active_keyboards[i] == ks_selected_keyboard) {
                found = true;
                break;
            }
        }
        if (!found) {
            ks_selected_keyboard = active_keyboards[0];
            LOG_INF("Selected keyboard lost, switched to index %d", ks_selected_keyboard);
        }
    }

    /* Recreate entries if count changed */
    if (active_count != ks_entry_count) {
        LOG_INF("Keyboard count changed: %d -> %d", ks_entry_count, active_count);

        /* Destroy all existing entries */
        for (int i = 0; i < ks_entry_count; i++) {
            ks_destroy_entry(&ks_entries[i]);
        }
        ks_entry_count = 0;

        /* Create new entries */
        int y_pos = 55;  /* Start below title/channel selector */
        int spacing = 40;

        for (int i = 0; i < active_count; i++) {
            int kbd_idx = active_keyboards[i];
            if (!zmk_status_scanner_copy_keyboard(kbd_idx, &kbd)) continue;

            const char *name = kbd.ble_name[0] ? kbd.ble_name : "Unknown";
            uint8_t channel = kbd.data.channel;  /* Get keyboard's channel */
            ks_create_entry(i, y_pos + (i * spacing), kbd_idx, name, kbd.rssi, channel);
        }
        ks_entry_count = active_count;
    } else {
        /* Just update existing entries (same channel filter as creation path) */
        int entry_idx = 0;
        for (int i = 0; i < CONFIG_PROSPECTOR_MAX_KEYBOARDS && entry_idx < ks_entry_count; i++) {
            if (!zmk_status_scanner_copy_keyboard(i, &kbd)) continue;

            /* Apply same channel filter as creation path */
            if (scanner_ch != CHANNEL_ALL && kbd.data.channel != scanner_ch) {
                continue;
            }

            struct ks_keyboard_entry *entry = &ks_entries[entry_idx];
            if (!entry->container) {
                entry_idx++;
                continue;
            }

            /* Update name */
            const char *name = kbd.ble_name[0] ? kbd.ble_name : "Unknown";
            lv_label_set_text(entry->name_label, name);

            /* Update RSSI */
            uint8_t bars = ks_rssi_to_bars(kbd.rssi);
            lv_bar_set_value(entry->rssi_bar, bars, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(entry->rssi_bar, ks_get_rssi_color(bars), LV_PART_INDICATOR);
            char rssi_buf[16];
            snprintf(rssi_buf, sizeof(rssi_buf), "%ddBm", kbd.rssi);
            lv_label_set_text(entry->rssi_label, rssi_buf);

            /* Update selection styling */
            bool is_selected = (entry->keyboard_index == ks_selected_keyboard);
            if (is_selected) {
                lv_obj_set_style_bg_color(entry->container, lv_color_hex(0x2A4A6A), 0);
                lv_obj_set_style_border_color(entry->container, lv_color_hex(0x4A90E2), 0);
                lv_obj_set_style_border_width(entry->container, 2, 0);
            } else {
                lv_obj_set_style_bg_color(entry->container, lv_color_hex(0x1A1A1A), 0);
                lv_obj_set_style_border_color(entry->container, lv_color_hex(0x303030), 0);
                lv_obj_set_style_border_width(entry->container, 1, 0);
            }

            entry_idx++;
        }
    }
}

/* LVGL timer callback for periodic updates */
static void ks_update_timer_cb(lv_timer_t *timer) {
    ARG_UNUSED(timer);

    if (transition_in_progress || ui_interaction_active) {
        return;
    }

    ks_update_entries();
}

static void destroy_keyboard_select_widgets(void) {
    LOG_INF("Destroying keyboard select widgets...");

    /* Stop update timer */
    if (ks_update_timer) {
        lv_timer_del(ks_update_timer);
        ks_update_timer = NULL;
    }

    /* Destroy all keyboard entries */
    for (int i = 0; i < ks_entry_count; i++) {
        ks_destroy_entry(&ks_entries[i]);
    }
    ks_entry_count = 0;

    /* Close popup if open */
    ks_close_channel_popup();

    /* Destroy channel selector widgets */
    if (ks_channel_container) { lv_obj_del(ks_channel_container); ks_channel_container = NULL; }
    ks_channel_value = NULL;  /* Deleted with container */

    /* Destroy other widgets */
    if (ks_nav_hint) { lv_obj_del(ks_nav_hint); ks_nav_hint = NULL; }
    if (ks_title_label) { lv_obj_del(ks_title_label); ks_title_label = NULL; }

    LOG_INF("Keyboard select widgets destroyed");
}

static void create_keyboard_select_widgets(void) {
    LOG_INF("Creating keyboard select widgets...");

    /* Get current selection from scanner_core.c */
    ks_selected_keyboard = scanner_get_selected_keyboard();
    LOG_INF("Current selected keyboard: %d", ks_selected_keyboard);

    /* Title (left side) */
    ks_title_label = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ks_title_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(ks_title_label, lv_color_white(), 0);
    lv_label_set_text(ks_title_label, "Keyboards");
    lv_obj_align(ks_title_label, LV_ALIGN_TOP_LEFT, 15, 15);

    /* ========== Channel Badge (right side of header) ========== */
    /* "Ch:" label + colored badge - tappable */

    /* "Ch:" prefix label - clickable */
    lv_obj_t *ch_prefix = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ch_prefix, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ch_prefix, lv_color_hex(0x808080), 0);
    lv_label_set_text(ch_prefix, "Ch:");
    lv_obj_align(ch_prefix, LV_ALIGN_TOP_RIGHT, -55, 19);
    lv_obj_add_flag(ch_prefix, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ch_prefix, ks_channel_display_cb, LV_EVENT_CLICKED, NULL);

    /* Channel badge - use simple btn for reliable click */
    ks_channel_container = lv_btn_create(screen_obj);
    lv_obj_set_size(ks_channel_container, 36, 24);
    lv_obj_align(ks_channel_container, LV_ALIGN_TOP_RIGHT, -15, 16);
    lv_obj_set_style_radius(ks_channel_container, 6, 0);
    lv_obj_set_style_pad_all(ks_channel_container, 0, 0);
    lv_obj_set_style_shadow_width(ks_channel_container, 0, 0);
    lv_obj_set_style_bg_opa(ks_channel_container, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(ks_channel_container, ks_channel_display_cb, LV_EVENT_CLICKED, NULL);

    /* Channel value label (centered in badge) - also clickable, triggers same callback */
    ks_channel_value = lv_label_create(ks_channel_container);
    lv_obj_set_style_text_font(ks_channel_value, &lv_font_montserrat_12, 0);
    lv_obj_center(ks_channel_value);
    lv_obj_add_flag(ks_channel_value, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ks_channel_value, ks_channel_display_cb, LV_EVENT_CLICKED, NULL);
    ks_update_channel_display();

    /* Navigation hint */
    ks_nav_hint = lv_label_create(screen_obj);
    lv_obj_set_style_text_font(ks_nav_hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ks_nav_hint, lv_color_hex(0x808080), 0);
    lv_label_set_text(ks_nav_hint, LV_SYMBOL_DOWN " Main");
    lv_obj_align(ks_nav_hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    /* Create initial keyboard entries */
    ks_update_entries();

    /* Start update timer (1 second interval) */
    ks_update_timer = lv_timer_create(ks_update_timer_cb, 1000, NULL);

    LOG_INF("Keyboard select widgets created (%d keyboards)", ks_entry_count);
}

/* ========== Prospector Display (Carrefinho-inspired layouts) ========== */

static void destroy_prospector_display_widgets(void) {
    prospector_display_active = false;
    prospector_layouts_destroy();
    LOG_INF("Prospector Display destroyed");
}

static void create_prospector_display_widgets(void) {
    LOG_INF("Creating Prospector Display...");

    /* Dark background */
    lv_obj_set_style_bg_color(screen_obj, lv_color_black(), 0);

    /* Initialize layout system on the screen object */
    prospector_layouts_init(screen_obj);

    /* Restore saved layout style from NVS */
    uint8_t saved_layout = display_settings_get_layout();
    if (saved_layout != (uint8_t)prospector_layouts_get_style()) {
        prospector_layouts_set_style((prospector_layout_t)saved_layout);
    }

    prospector_display_active = true;

    LOG_INF("Prospector Display created (%s)",
            prospector_layouts_get_name(prospector_layouts_get_style()));
}

/* ========== Swipe Processing (runs in LVGL timer = Main Thread) ========== */

#if IS_ENABLED(CONFIG_PROSPECTOR_TOUCH_ENABLED)
/**
 * Helper: Register LVGL input device (call once when first settings screen shown)
 */
static void ensure_lvgl_indev_registered(void) {
    if (!lvgl_indev_registered) {
        LOG_INF("Registering LVGL input device for touch interactions...");
        int ret = touch_handler_register_lvgl_indev();
        if (ret == 0) {
            lvgl_indev_registered = true;
            LOG_INF("LVGL input device registered successfully");
        } else {
            LOG_ERR("Failed to register LVGL input device: %d", ret);
        }
    }
}
#else
/* No-op when touch is disabled */
static inline void ensure_lvgl_indev_registered(void) {}
#endif

/**
 * Process pending swipe in main thread context (LVGL timer callback)
 * This ensures all LVGL operations are thread-safe.
 *
 * DESIGN PRINCIPLE (from CLAUDE.md):
 * - ISR/Callback から LVGL API を呼ばない - フラグを立てるだけ
 * - すべての処理は Main Task で実行
 *
 * SCREEN NAVIGATION (visual finger direction):
 * - Main Screen → DOWN → Display Settings
 * - Main Screen → UP → Keyboard Select
 * - Main Screen → RIGHT → Quick Actions
 * - Display Settings → UP → Main Screen
 * - Keyboard Select → DOWN → Main Screen
 * - Quick Actions → LEFT → Main Screen
 *
 * Coordinate transform corrected - swipe directions now match user's physical gesture
 */
static void swipe_process_timer_cb(lv_timer_t *timer) {
    ARG_UNUSED(timer);

    /* Check for pending swipe */
    enum swipe_direction dir = pending_swipe;
    if (dir == SWIPE_DIRECTION_NONE) {
        return;  /* No pending swipe */
    }

    /* Clear pending flag immediately (atomic read-then-clear) */
    pending_swipe = SWIPE_DIRECTION_NONE;

    /* Skip if UI interaction in progress (slider dragging) */
    if (ui_interaction_active) {
        LOG_DBG("Swipe ignored - UI interaction in progress");
        return;
    }

    /* Skip if already transitioning */
    if (transition_in_progress) {
        LOG_WRN("Swipe ignored - transition already in progress");
        return;
    }

    LOG_INF("[MAIN THREAD] Processing swipe: direction=%d, current_screen=%d",
            dir, current_screen);

    /* Set transition flag to protect against concurrent operations */
    transition_in_progress = true;

    switch (dir) {
    case SWIPE_DIRECTION_DOWN:
        /* Prospector Display: cycle layout */
        if (current_screen == SCREEN_PROSPECTOR_DISPLAY) {
            LOG_INF(">>> Prospector Display: next layout");
            prospector_layouts_next();
            display_settings_set_layout((uint8_t)prospector_layouts_get_style());
            break;
        }
        /* Main → Display Settings OR Keyboard Select → Main */
        if (current_screen == SCREEN_MAIN) {
            LOG_INF(">>> Transitioning: MAIN -> DISPLAY_SETTINGS");
            destroy_main_screen_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_hex(0x0A0A0A), 0);
            lv_obj_invalidate(screen_obj);
            create_display_settings_widgets();
            ensure_lvgl_indev_registered();  /* Register for slider/switch touch */
            current_screen = SCREEN_DISPLAY_SETTINGS;
            LOG_INF(">>> Transition complete");
        } else if (current_screen == SCREEN_KEYBOARD_SELECT) {
            LOG_INF(">>> Transitioning: KEYBOARD_SELECT -> MAIN");
            destroy_keyboard_select_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_black(), 0);
            lv_obj_invalidate(screen_obj);
            create_main_screen_widgets();
            current_screen = SCREEN_MAIN;
            scanner_msg_send_display_refresh();
            LOG_INF(">>> Transition complete");
        }
        break;

    case SWIPE_DIRECTION_UP:
        /* Prospector Display: cycle layout (reverse) */
        if (current_screen == SCREEN_PROSPECTOR_DISPLAY) {
            LOG_INF(">>> Prospector Display: prev layout");
            prospector_layouts_prev();
            display_settings_set_layout((uint8_t)prospector_layouts_get_style());
            break;
        }
        /* Display Settings → Main OR Main → Keyboard Select */
        if (current_screen == SCREEN_DISPLAY_SETTINGS) {
            LOG_INF(">>> Transitioning: DISPLAY_SETTINGS -> MAIN");
            display_settings_save_if_dirty();
            destroy_display_settings_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_black(), 0);
            lv_obj_invalidate(screen_obj);
            create_main_screen_widgets();
            current_screen = SCREEN_MAIN;
            scanner_msg_send_display_refresh();
            LOG_INF(">>> Transition complete");
        } else if (current_screen == SCREEN_MAIN) {
            LOG_INF(">>> Transitioning: MAIN -> KEYBOARD_SELECT");
            destroy_main_screen_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_hex(0x0A0A0A), 0);
            lv_obj_invalidate(screen_obj);
            create_keyboard_select_widgets();
            ensure_lvgl_indev_registered();  /* Register for keyboard entry touch */
            current_screen = SCREEN_KEYBOARD_SELECT;
            LOG_INF(">>> Transition complete");
        }
        break;

    case SWIPE_DIRECTION_LEFT:
        /* Main → Pong Wars OR Quick Actions → Main */
        if (current_screen == SCREEN_MAIN) {
            LOG_INF(">>> Transitioning: MAIN -> PROSPECTOR_DISPLAY");
            destroy_main_screen_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_black(), 0);
            lv_obj_invalidate(screen_obj);
            create_prospector_display_widgets();
            ensure_lvgl_indev_registered();  /* Register for tap-to-reset */
            current_screen = SCREEN_PROSPECTOR_DISPLAY;
            LOG_INF(">>> Transition complete");
        } else if (current_screen == SCREEN_SYSTEM_SETTINGS) {
            LOG_INF(">>> Transitioning: QUICK_ACTIONS -> MAIN");
            display_settings_save_if_dirty();
            destroy_system_settings_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_black(), 0);
            lv_obj_invalidate(screen_obj);
            create_main_screen_widgets();
            current_screen = SCREEN_MAIN;
            scanner_msg_send_display_refresh();
            LOG_INF(">>> Transition complete");
        } else if (current_screen == SCREEN_KEYBOARD_SELECT) {
            /* Channel decrement on left swipe */
            ks_close_channel_popup();  /* Close popup if open */
            ks_channel_decrement();
            LOG_INF(">>> Keyboard Select: Channel decremented");
        }
        break;

    case SWIPE_DIRECTION_RIGHT:
        /* Pong Wars → Main OR Main → Quick Actions */
        if (current_screen == SCREEN_PROSPECTOR_DISPLAY) {
            LOG_INF(">>> Transitioning: PROSPECTOR_DISPLAY -> MAIN");
            display_settings_save_if_dirty();
            destroy_prospector_display_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_black(), 0);
            lv_obj_invalidate(screen_obj);
            create_main_screen_widgets();
            current_screen = SCREEN_MAIN;
            scanner_msg_send_display_refresh();
            LOG_INF(">>> Transition complete");
        } else if (current_screen == SCREEN_MAIN) {
            LOG_INF(">>> Transitioning: MAIN -> QUICK_ACTIONS");
            destroy_main_screen_widgets();
            lv_obj_clean(screen_obj);
            lv_obj_set_style_bg_color(screen_obj, lv_color_hex(0x0A0A0A), 0);
            lv_obj_invalidate(screen_obj);
            create_system_settings_widgets();
            ensure_lvgl_indev_registered();  /* Register for button touch */
            current_screen = SCREEN_SYSTEM_SETTINGS;
            LOG_INF(">>> Transition complete");
        } else if (current_screen == SCREEN_KEYBOARD_SELECT) {
            /* Channel increment on right swipe */
            ks_close_channel_popup();  /* Close popup if open */
            ks_channel_increment();
            LOG_INF(">>> Keyboard Select: Channel incremented");
        }
        break;

    case SWIPE_DIRECTION_DOUBLE_TAP:
        /* Double-tap: cycle color palette on Prospector Display */
        if (current_screen == SCREEN_PROSPECTOR_DISPLAY) {
            LOG_INF(">>> Prospector Display: cycle palette (double-tap)");
            prospector_layouts_cycle_palette();
        }
        break;

    default:
        LOG_DBG("Swipe direction not handled for current screen: dir=%d, screen=%d",
                dir, current_screen);
        break;
    }

    /* Clear transition flag */
    transition_in_progress = false;
}

/* ========== Swipe Event Handler (runs in ISR context - just set flag!) ========== */

/**
 * ZMK event listener - runs synchronously in the thread that raises the event.
 * Since touch_handler raises events from INPUT thread (ISR context),
 * this listener ALSO runs in ISR context!
 *
 * CRITICAL: Do NOT call LVGL APIs here! Just set a flag for main thread processing.
 */
static int swipe_gesture_listener(const zmk_event_t *eh) {
    const struct zmk_swipe_gesture_event *ev = as_zmk_swipe_gesture_event(eh);
    if (ev == NULL) return ZMK_EV_EVENT_BUBBLE;

    /* Skip if already have pending swipe (debounce) */
    if (pending_swipe != SWIPE_DIRECTION_NONE) {
        LOG_DBG("Swipe queued - already have pending swipe");
        return ZMK_EV_EVENT_BUBBLE;
    }

    LOG_INF("[ISR] Swipe event received: direction=%d (queuing for main thread)",
            ev->direction);

    /* Just set the flag - processing happens in LVGL timer (main thread) */
    pending_swipe = ev->direction;

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(swipe_gesture, swipe_gesture_listener);
ZMK_SUBSCRIPTION(swipe_gesture, zmk_swipe_gesture_event);
