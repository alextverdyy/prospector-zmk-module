/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Dongle-mode backend for Prospector UI: feeds custom_status_screen.c directly
 * from local ZMK Split Central events instead of BLE advertisement scanning.
 */

#include <zephyr/kernel.h>

#if IS_ENABLED(CONFIG_PROSPECTOR_MODE_DONGLE)

#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include <zmk/keymap.h>
#include <zmk/hid.h>
#include <zmk/ble.h>
#include <zmk/usb.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/modifiers_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/status_advertisement.h>
#include <zmk/status_scanner.h>
#include <zmk/scanner_core.h>

LOG_MODULE_REGISTER(dongle_core, LOG_LEVEL_INF);

#define WPM_HISTORY_SIZE 60
#define WPM_WINDOW_SECONDS 30
#define WPM_WINDOW_MULTIPLIER (60 / WPM_WINDOW_SECONDS)
#define WPM_DECAY_TIMEOUT_MS (WPM_WINDOW_SECONDS * 2 * 1000)

/* Weak liveness hook overridden by fault_recovery.c when watchdog is enabled. */
__attribute__((weak)) void scanner_core_process_alive(void) {
}

volatile int8_t scanner_signal_rssi = 0;
volatile int32_t scanner_signal_rate_x100 = 0;

static struct k_mutex dongle_mutex;
static bool mutex_initialized = false;

static struct pending_display_data pending_data = {0};
static struct pending_display_data last_snapshot = {0};
static bool first_snapshot_sent = false;

static uint8_t peripheral_batteries[3] = {0, 0, 0};

/* Rolling WPM state (matches status_advertisement.c) */
static uint8_t wpm_key_history[WPM_HISTORY_SIZE] = {0};
static uint32_t wpm_history_index = 0;
static uint32_t wpm_last_second = 0;
static uint8_t wpm_current_second_keys = 0;
static uint32_t last_activity_time = 0;
static uint8_t current_wpm = 0;

static struct k_work_delayable dongle_tick_work;

static uint8_t read_modifiers_mask(void) {
    uint8_t modifier_flags = 0;
    struct zmk_hid_keyboard_report *report = zmk_hid_get_keyboard_report();
    if (!report) {
        return 0;
    }

    uint8_t mods = report->body.modifiers;
    if (mods & (0x01 | 0x10)) {
        modifier_flags |= ZMK_MOD_FLAG_LCTL | ZMK_MOD_FLAG_RCTL;
    }
    if (mods & (0x02 | 0x20)) {
        modifier_flags |= ZMK_MOD_FLAG_LSFT | ZMK_MOD_FLAG_RSFT;
    }
    if (mods & (0x04 | 0x40)) {
        modifier_flags |= ZMK_MOD_FLAG_LALT | ZMK_MOD_FLAG_RALT;
    }
    if (mods & (0x08 | 0x80)) {
        modifier_flags |= ZMK_MOD_FLAG_LGUI | ZMK_MOD_FLAG_RGUI;
    }
    return modifier_flags;
}

static void advance_wpm_clock(uint32_t now) {
    uint32_t current_second = now / 1000;
    if (wpm_last_second == 0) {
        wpm_last_second = current_second;
        return;
    }

    if (current_second != wpm_last_second) {
        uint32_t seconds_elapsed = current_second - wpm_last_second;
        for (uint32_t i = 0; i < seconds_elapsed && i < WPM_HISTORY_SIZE; i++) {
            wpm_history_index = (wpm_history_index + 1) % WPM_HISTORY_SIZE;
            wpm_key_history[wpm_history_index] = (i == 0) ? wpm_current_second_keys : 0;
        }
        wpm_last_second = current_second;
        wpm_current_second_keys = 0;
    }
}

static uint8_t compute_wpm_locked(void) {
    uint32_t now = k_uptime_get_32();
    advance_wpm_clock(now);

    uint32_t time_since_activity = now - last_activity_time;
    if (last_activity_time == 0 || time_since_activity > WPM_DECAY_TIMEOUT_MS) {
        current_wpm = 0;
        memset(wpm_key_history, 0, sizeof(wpm_key_history));
        wpm_history_index = 0;
        wpm_current_second_keys = 0;
        wpm_last_second = now / 1000;
        return 0;
    }

    uint32_t window_keys = wpm_current_second_keys;
    for (uint32_t i = 0; i < WPM_WINDOW_SECONDS && i < WPM_HISTORY_SIZE; i++) {
        uint32_t idx = (wpm_history_index + WPM_HISTORY_SIZE - i) % WPM_HISTORY_SIZE;
        window_keys += wpm_key_history[idx];
    }

    if (window_keys > 0) {
        uint32_t new_wpm = (window_keys * 12 * WPM_WINDOW_MULTIPLIER) / WPM_WINDOW_SECONDS;
        if (current_wpm == 0 || abs((int)new_wpm - (int)current_wpm) > 50) {
            current_wpm = (uint8_t)(new_wpm > 255 ? 255 : new_wpm);
        } else {
            uint32_t smoothed = (new_wpm * 7 + current_wpm * 3) / 10;
            current_wpm = (uint8_t)(smoothed > 255 ? 255 : smoothed);
        }
    }

    if (time_since_activity > 5000 && current_wpm > 0) {
        float idle_seconds = (time_since_activity - 5000) / 1000.0f;
        float decay_factor = 1.0f - (idle_seconds / (float)WPM_WINDOW_SECONDS);
        if (decay_factor < 0.0f) {
            decay_factor = 0.0f;
        }
        current_wpm = (uint8_t)(current_wpm * decay_factor);
    }

    return current_wpm;
}

static void refresh_snapshot_locked(bool force_pending) {
    struct pending_display_data next = {0};

    strncpy(next.device_name, CONFIG_ZMK_KEYBOARD_NAME, sizeof(next.device_name) - 1);

    uint8_t layer = zmk_keymap_highest_layer_active();
    next.layer = layer;

    const char *lname = zmk_keymap_layer_name(layer);
    if (lname && lname[0] != '\0') {
        size_t len = strlen(lname);
        if (len > sizeof(next.layer_name)) {
            len = sizeof(next.layer_name);
        }
        memcpy(next.layer_name, lname, len);
    } else {
        char tmp[8];
        snprintf(tmp, sizeof(tmp), "L%d", layer % 10);
        memcpy(next.layer_name, tmp, strlen(tmp));
    }

    next.wpm = compute_wpm_locked();
    next.modifiers = read_modifiers_mask();

#if IS_ENABLED(CONFIG_ZMK_USB)
    next.usb_ready = zmk_usb_is_hid_ready();
#else
    next.usb_ready = false;
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE) && (IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) || !IS_ENABLED(CONFIG_ZMK_SPLIT))
    next.ble_connected = zmk_ble_active_profile_is_connected();
    next.ble_bonded = !zmk_ble_active_profile_is_open();
    next.profile = zmk_ble_active_profile_index();
#else
    next.ble_connected = false;
    next.ble_bonded = false;
    next.profile = 0;
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    next.bat[0] = peripheral_batteries[CONFIG_PROSPECTOR_DONGLE_LEFT_PERIPHERAL];
    next.bat[1] = peripheral_batteries[CONFIG_PROSPECTOR_DONGLE_RIGHT_PERIPHERAL];
#else
    next.bat[0] = 0;
    next.bat[1] = 0;
#endif
    next.bat[2] = 0;
    next.bat[3] = 0;

    next.rssi = 0;
    next.rate_hz = 0.0f;
    next.scanner_battery = 0;
    next.scanner_battery_pending = false;
    next.no_keyboards = false;

    next.kb_version_major = PROSPECTOR_MODULE_VERSION_MAJOR;
    next.kb_version_minor = PROSPECTOR_MODULE_VERSION_MINOR;
    next.kb_version_patch = PROSPECTOR_MODULE_VERSION_PATCH;
    next.kb_version_dev = PROSPECTOR_MODULE_VERSION_DEV != 0;
    next.kb_version_valid = true;

    bool changed = !first_snapshot_sent ||
                   next.layer != last_snapshot.layer ||
                   memcmp(next.layer_name, last_snapshot.layer_name, 4) != 0 ||
                   next.wpm != last_snapshot.wpm ||
                   next.usb_ready != last_snapshot.usb_ready ||
                   next.ble_connected != last_snapshot.ble_connected ||
                   next.ble_bonded != last_snapshot.ble_bonded ||
                   next.profile != last_snapshot.profile ||
                   next.modifiers != last_snapshot.modifiers ||
                   memcmp(next.bat, last_snapshot.bat, sizeof(next.bat)) != 0 ||
                   strcmp(next.device_name, last_snapshot.device_name) != 0;

    if (force_pending || changed) {
        next.update_pending = true;
        pending_data = next;
        last_snapshot = next;
        first_snapshot_sent = true;
    }
}

static void trigger_update(bool force_pending) {
    if (!mutex_initialized) {
        return;
    }
    if (k_mutex_lock(&dongle_mutex, K_MSEC(50)) != 0) {
        return;
    }
    refresh_snapshot_locked(force_pending);
    k_mutex_unlock(&dongle_mutex);
}

static void dongle_tick_handler(struct k_work *work) {
    ARG_UNUSED(work);
    scanner_core_process_alive();
    trigger_update(false);
    k_work_schedule(&dongle_tick_work, K_SECONDS(1));
}

static int dongle_layer_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    trigger_update(true);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(prospector_dongle_layer, dongle_layer_listener);
ZMK_SUBSCRIPTION(prospector_dongle_layer, zmk_layer_state_changed);

static int dongle_modifiers_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    trigger_update(true);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(prospector_dongle_modifiers, dongle_modifiers_listener);
ZMK_SUBSCRIPTION(prospector_dongle_modifiers, zmk_modifiers_state_changed);

static int dongle_position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev && ev->state && mutex_initialized) {
        if (k_mutex_lock(&dongle_mutex, K_MSEC(50)) == 0) {
            uint32_t now = k_uptime_get_32();
            last_activity_time = now;
            advance_wpm_clock(now);
            wpm_current_second_keys++;
            refresh_snapshot_locked(false);
            k_mutex_unlock(&dongle_mutex);
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(prospector_dongle_position, dongle_position_listener);
ZMK_SUBSCRIPTION(prospector_dongle_position, zmk_position_state_changed);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static int dongle_peripheral_battery_listener(const zmk_event_t *eh) {
    const struct zmk_peripheral_battery_state_changed *ev = as_zmk_peripheral_battery_state_changed(eh);
    if (ev && ev->source < 3 && mutex_initialized) {
        if (k_mutex_lock(&dongle_mutex, K_MSEC(50)) == 0) {
            peripheral_batteries[ev->source] = ev->state_of_charge;
            refresh_snapshot_locked(true);
            k_mutex_unlock(&dongle_mutex);
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(prospector_dongle_peripheral_battery, dongle_peripheral_battery_listener);
ZMK_SUBSCRIPTION(prospector_dongle_peripheral_battery, zmk_peripheral_battery_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE) && (IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) || !IS_ENABLED(CONFIG_ZMK_SPLIT))
static int dongle_profile_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    trigger_update(true);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(prospector_dongle_profile, dongle_profile_listener);
ZMK_SUBSCRIPTION(prospector_dongle_profile, zmk_ble_active_profile_changed);
#endif

bool scanner_get_pending_update(struct pending_display_data *out) {
    if (!mutex_initialized || !out) {
        return false;
    }
    if (k_mutex_lock(&dongle_mutex, K_MSEC(50)) != 0) {
        return false;
    }
    bool has_update = pending_data.update_pending;
    if (has_update) {
        *out = pending_data;
        pending_data.update_pending = false;
    }
    k_mutex_unlock(&dongle_mutex);
    return has_update;
}

bool scanner_is_signal_pending(void) {
    return false;
}

bool scanner_get_pending_battery(int *level) {
    ARG_UNUSED(level);
    return false;
}

bool scanner_get_kb_version(uint8_t *major, uint8_t *minor, uint8_t *patch,
                            bool *is_dev, char *name, size_t name_len) {
    if (major) {
        *major = PROSPECTOR_MODULE_VERSION_MAJOR;
    }
    if (minor) {
        *minor = PROSPECTOR_MODULE_VERSION_MINOR;
    }
    if (patch) {
        *patch = PROSPECTOR_MODULE_VERSION_PATCH;
    }
    if (is_dev) {
        *is_dev = PROSPECTOR_MODULE_VERSION_DEV != 0;
    }
    if (name && name_len > 0) {
        strncpy(name, CONFIG_ZMK_KEYBOARD_NAME, name_len - 1);
        name[name_len - 1] = '\0';
    }
    return true;
}

int scanner_get_selected_keyboard(void) {
    return 0;
}

int scanner_set_selected_keyboard(int index) {
    ARG_UNUSED(index);
    trigger_update(true);
    return 0;
}

int scanner_msg_send_display_refresh(void) {
    trigger_update(true);
    return 0;
}

bool zmk_status_scanner_copy_keyboard(int index, struct zmk_keyboard_status *out) {
    if (!mutex_initialized || !out || index != 0) {
        return false;
    }
    if (k_mutex_lock(&dongle_mutex, K_MSEC(50)) != 0) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->active = true;
    out->last_seen = k_uptime_get_32();
    out->rssi = 0;
    strncpy(out->ble_name, CONFIG_ZMK_KEYBOARD_NAME, sizeof(out->ble_name) - 1);

    out->data.version = PROSPECTOR_ENCODE_VERSION();
    out->data.active_layer = (uint8_t)last_snapshot.layer;
    out->data.profile_slot = PROSPECTOR_ENCODE_PROFILE_SLOT(last_snapshot.profile);
    out->data.battery_level = (uint8_t)last_snapshot.bat[0];
    out->data.peripheral_battery[0] = (uint8_t)last_snapshot.bat[1];
    out->data.peripheral_battery[1] = (uint8_t)last_snapshot.bat[2];
    out->data.peripheral_battery[2] = (uint8_t)last_snapshot.bat[3];
    memcpy(out->data.layer_name, last_snapshot.layer_name, 4);
    out->data.modifier_flags = last_snapshot.modifiers;
    out->data.wpm_value = (uint8_t)last_snapshot.wpm;

    uint8_t flags = 0;
    if (last_snapshot.usb_ready) {
        flags |= ZMK_STATUS_FLAG_USB_CONNECTED | ZMK_STATUS_FLAG_USB_HID_READY;
    }
    if (last_snapshot.ble_connected) {
        flags |= ZMK_STATUS_FLAG_BLE_CONNECTED;
    }
    if (last_snapshot.ble_bonded) {
        flags |= ZMK_STATUS_FLAG_BLE_BONDED;
    }
    out->data.status_flags = flags;

    k_mutex_unlock(&dongle_mutex);
    return true;
}

static int dongle_core_init(void) {
    k_mutex_init(&dongle_mutex);
    mutex_initialized = true;

    trigger_update(true);
    k_work_init_delayable(&dongle_tick_work, dongle_tick_handler);
    k_work_schedule(&dongle_tick_work, K_MSEC(200));

    LOG_INF("Prospector dongle_core initialized (%s)", CONFIG_ZMK_KEYBOARD_NAME);
    return 0;
}

SYS_INIT(dongle_core_init, APPLICATION, 90);

#endif /* CONFIG_PROSPECTOR_MODE_DONGLE */
