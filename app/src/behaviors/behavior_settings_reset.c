/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_settings_reset

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/retention/retention.h>
#include <zephyr/sys/reboot.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/settings.h>

#if IS_ENABLED(CONFIG_ZMK_RGB_INDICATOR)
#include <zmk/rgb_indicator.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define HOLD_TIME_MS DT_INST_PROP(0, hold_time_ms)
#define SETTINGS_RESET_REQUEST 0xA5

static const struct device *const retention =
    DEVICE_DT_GET(DT_CHOSEN(zmk_settings_reset_retention));

/* Sent by the central half to the peripheral half as param1. */
enum settings_reset_command {
    SETTINGS_RESET_HOLD_START,
    SETTINGS_RESET_HOLD_CANCEL,
    SETTINGS_RESET_EXECUTE,
};

static void set_blink(bool active) {
#if IS_ENABLED(CONFIG_ZMK_RGB_INDICATOR)
    zmk_rgb_indicator_set_settings_reset_blink(active);
#endif
}

/*
 * Erasing the settings partition takes seconds or times out while the radio is active, so only
 * record the request here and erase on the next boot, before Bluetooth starts.
 */
static void reboot_work_handler(struct k_work *work) {
    const uint8_t request = SETTINGS_RESET_REQUEST;
    int err = retention_write(retention, 0, &request, sizeof(request));
    if (err < 0) {
        LOG_ERR("Failed to record the settings reset request (%d)", err);
    }

    sys_reboot(SYS_REBOOT_WARM);
}

static K_WORK_DELAYABLE_DEFINE(reboot_work, reboot_work_handler);

static int erase_settings_if_requested(void) {
    uint8_t request = 0;
    int err = retention_read(retention, 0, &request, sizeof(request));
    if (err < 0 || request != SETTINGS_RESET_REQUEST) {
        return 0;
    }

    err = zmk_settings_erase();
    if (err) {
        LOG_ERR("Failed to erase settings (%d)", err);
    }

    return retention_clear(retention);
}

/* Must run before Bluetooth is enabled and before settings are loaded. */
SYS_INIT(erase_settings_if_requested, APPLICATION, 0);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

static struct zmk_behavior_binding_event held_event;

static void send_to_peripherals(enum settings_reset_command command) {
    struct zmk_behavior_binding binding = {.behavior_dev = DEVICE_DT_NAME(DT_DRV_INST(0)),
                                           .param1 = command};

    for (int i = 0; i < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; i++) {
        zmk_split_central_invoke_behavior(i, &binding, held_event, true);
    }
}

static void hold_work_handler(struct k_work *work) {
    if (!zmk_split_central_peripherals_connected()) {
        LOG_WRN("Not resetting settings: the other half is not connected");
        return;
    }

    send_to_peripherals(SETTINGS_RESET_EXECUTE);
    /* Give the command time to reach the other half before rebooting. */
    k_work_schedule(&reboot_work, K_MSEC(500));
}

static K_WORK_DELAYABLE_DEFINE(hold_work, hold_work_handler);

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    held_event = event;
    set_blink(true);
    send_to_peripherals(SETTINGS_RESET_HOLD_START);
    k_work_schedule(&hold_work, K_MSEC(HOLD_TIME_MS));

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    k_work_cancel_delayable(&hold_work);
    set_blink(false);
    send_to_peripherals(SETTINGS_RESET_HOLD_CANCEL);

    return ZMK_BEHAVIOR_OPAQUE;
}

#else

static void blink_timeout_handler(struct k_work *work) { set_blink(false); }

static K_WORK_DELAYABLE_DEFINE(blink_timeout_work, blink_timeout_handler);

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    switch (binding->param1) {
    case SETTINGS_RESET_HOLD_START:
        set_blink(true);
        /* Stop blinking even if the cancel command is lost along with the split connection. */
        k_work_reschedule(&blink_timeout_work, K_MSEC(HOLD_TIME_MS + 1000));
        break;
    case SETTINGS_RESET_HOLD_CANCEL:
        k_work_cancel_delayable(&blink_timeout_work);
        set_blink(false);
        break;
    case SETTINGS_RESET_EXECUTE:
        k_work_schedule(&reboot_work, K_NO_WAIT);
        break;
    default:
        return -EINVAL;
    }

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

static const struct behavior_driver_api settings_reset_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &settings_reset_driver_api);
