#include "boot.h"
#include "settings.h"
#include "persistent_dict.h"
#include "wifi_manager.h"
#include "mdns_setup.h"
#include "captive_portal.h"
#include "webserver.h"
#include "asset_cache.h"
#include "theme_migration.h"
#include "ota_update.h"
#include "routes.h"
#include "leds.h"
#include "animation.h"
#include "lighting.h"
#include "audio_player.h"
#include "sound_manager.h"
#include "billboard.h"
#include "comms.h"
#include "timing.h"
#include "ip_announcement.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_littlefs.h"
#include "esp_intr_alloc.h"
#include "json_helpers.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>
#include <stdlib.h>
#include <time.h>

static const char *TAG = "boot";

esp_err_t boot_seed_defaults(void)
{
    persistent_dict_t *sys_settings = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);
    if (!sys_settings) {
        ESP_LOGE(TAG, "Failed to open system settings storage");
        return ESP_FAIL;
    }

    /* Seed hostname */
    if (!persistent_dict_get(sys_settings, "hostname")) {
        cJSON *val = cJSON_CreateString(DEFAULT_HOSTNAME);
        persistent_dict_set(sys_settings, "hostname", val);
    }

    /* Seed theme */
    if (!persistent_dict_get(sys_settings, "theme")) {
        cJSON *val = cJSON_CreateString(DEFAULT_THEME);
        persistent_dict_set(sys_settings, "theme", val);
    }

    /* Seed stored_ip_address (tracks the last-announced IP; mirrors
     * settings.py's _SYSTEM_SETTINGS_DEFAULTS["stored_ip_address"]) */
    if (!persistent_dict_get(sys_settings, "stored_ip_address")) {
        cJSON *val = cJSON_CreateString(DEFAULT_STORED_IP_ADDRESS);
        persistent_dict_set(sys_settings, "stored_ip_address", val);
    }

    /* Seed WiFi. "networks" is a list of {ssid,password} -- every network
     * the device has ever been given, tried in order of signal strength at
     * connect time (see wifi_manager_connect_known()) -- rather than a
     * single ssid/password pair. */
    if (!persistent_dict_get(sys_settings, "wifi")) {
        cJSON *wifi = cJSON_CreateObject();
        cJSON *networks = cJSON_CreateArray();
        if (strlen(DEFAULT_WIFI_SSID) > 0) {
            cJSON *net = cJSON_CreateObject();
            cJSON_AddStringToObject(net, "ssid", DEFAULT_WIFI_SSID);
            cJSON_AddStringToObject(net, "password", DEFAULT_WIFI_PASSWORD);
            cJSON_AddItemToArray(networks, net);
        }
        cJSON_AddItemToObject(wifi, "networks", networks);
        cJSON_AddBoolToObject(wifi, "blink_on_connect", DEFAULT_WIFI_BLINK_ON_CONNECT);
        cJSON_AddBoolToObject(wifi, "print_on_connect", DEFAULT_WIFI_PRINT_ON_CONNECT);
        persistent_dict_set(sys_settings, "wifi", wifi);
    } else {
        /* One-time migration for a device set up before "networks"
         * existed: fold its single stored ssid/password into the new list
         * so it keeps connecting without the user re-entering anything. */
        cJSON *wifi = persistent_dict_get(sys_settings, "wifi");
        if (!json_get_array(wifi, "networks")) {
            const char *old_ssid = json_get_string(wifi, "ssid", "");
            cJSON *migrated = cJSON_CreateArray();
            if (old_ssid[0]) {
                cJSON *net = cJSON_CreateObject();
                cJSON_AddStringToObject(net, "ssid", old_ssid);
                cJSON_AddStringToObject(net, "password", json_get_string(wifi, "password", ""));
                cJSON_AddItemToArray(migrated, net);
                ESP_LOGI(TAG, "Migrated stored WiFi network '%s' into the networks list", old_ssid);
            }
            cJSON_DeleteItemFromObject(wifi, "networks");
            cJSON_AddItemToObject(wifi, "networks", migrated);
            persistent_dict_mark_dirty(sys_settings);
            persistent_dict_save(sys_settings);
        }
    }

    /* Seed pins */
    if (!persistent_dict_get(sys_settings, "pins")) {
        cJSON *pins = cJSON_CreateObject();
        cJSON_AddNumberToObject(pins, "led", DEFAULT_PIN_LED);
        cJSON_AddNumberToObject(pins, "button", DEFAULT_PIN_BUTTON);
        cJSON_AddNumberToObject(pins, "scl", DEFAULT_PIN_SCL);
        cJSON_AddNumberToObject(pins, "sda", DEFAULT_PIN_SDA);
        persistent_dict_set(sys_settings, "pins", pins);
    }

    /* Seed neopixels */
    if (!persistent_dict_get(sys_settings, "neopixels")) {
        static const int strip_pins[] = DEFAULT_NEOPIXEL_PINS;
        cJSON *neopixels = cJSON_CreateArray();
        for (size_t i = 0; i < sizeof(strip_pins) / sizeof(strip_pins[0]); i++) {
            cJSON *strip = cJSON_CreateObject();
            cJSON_AddNumberToObject(strip, "pin", strip_pins[i]);
            cJSON_AddNumberToObject(strip, "num", DEFAULT_NEOPIXEL_NUM);
            cJSON_AddStringToObject(strip, "color_order", DEFAULT_NEOPIXEL_COLOR_ORDER);
            cJSON_AddBoolToObject(strip, "brightness_curve", DEFAULT_NEOPIXEL_BRIGHTNESS_CURVE);
            cJSON_AddItemToArray(neopixels, strip);
        }
        persistent_dict_set(sys_settings, "neopixels", neopixels);
    }

    /* Seed audio_players with the default YX5200 wiring */
    if (!persistent_dict_get(sys_settings, "audio_players")) {
        static const int player_defaults[][3] = DEFAULT_AUDIO_PLAYERS;
        cJSON *players = cJSON_CreateArray();
        for (size_t i = 0; i < sizeof(player_defaults) / sizeof(player_defaults[0]); i++) {
            cJSON *player = cJSON_CreateObject();
            cJSON_AddNumberToObject(player, "uart", player_defaults[i][0]);
            cJSON_AddNumberToObject(player, "tx_pin", player_defaults[i][1]);
            cJSON_AddNumberToObject(player, "rx_pin", player_defaults[i][2]);
            cJSON_AddBoolToObject(player, "high_quality", false);
            cJSON_AddItemToArray(players, player);
        }
        persistent_dict_set(sys_settings, "audio_players", players);
    }

    /* Seed the power supply rating (amps) */
    if (!persistent_dict_get(sys_settings, "power_supply_amps")) {
        cJSON *val = cJSON_CreateNumber(DEFAULT_POWER_SUPPLY_AMPS);
        persistent_dict_set(sys_settings, "power_supply_amps", val);
    }

    /* Seed home-page brightness (percent; the slider's default) */
    if (!persistent_dict_get(sys_settings, "brightness")) {
        cJSON *val = cJSON_CreateNumber(DEFAULT_BRIGHTNESS_PERCENT);
        persistent_dict_set(sys_settings, "brightness", val);
    }

    /* Seed audio flags */
    if (!persistent_dict_get(sys_settings, "audio_reset_on_boot")) {
        cJSON *val = cJSON_CreateBool(DEFAULT_AUDIO_RESET_ON_BOOT);
        persistent_dict_set(sys_settings, "audio_reset_on_boot", val);
    }

    if (!persistent_dict_get(sys_settings, "audio_debug_logging")) {
        cJSON *val = cJSON_CreateBool(DEFAULT_AUDIO_DEBUG_LOGGING);
        persistent_dict_set(sys_settings, "audio_debug_logging", val);
    }

    /* Billboard is deliberately not seeded or activated -- see the longer
     * comment at its (removed) init call site below for why. Not seeding
     * a "billboard" key at all means a fresh device's settings don't carry
     * a phantom config for a feature that never runs, and specifically
     * avoids DEFAULT_BILLBOARD_CS (GPIO5) ending up in persisted settings
     * where it could collide with an unrelated pin choice elsewhere (e.g.
     * an audio module's UART RX). */

    persistent_dict_save(sys_settings);

    /* Seed lighting settings if file doesn't exist */
    persistent_dict_t *lighting = persistent_dict_open(STORAGE_LIGHTING_SETTINGS_FILE);
    if (lighting && !persistent_dict_get(lighting, "models")) {
        cJSON *models = cJSON_CreateObject();
        cJSON *default_model = cJSON_CreateObject();
        cJSON_AddItemToObject(default_model, "scenes", cJSON_CreateObject());
        cJSON_AddItemToObject(default_model, "effects", cJSON_CreateObject());
        cJSON_AddItemToObject(default_model, "filters", cJSON_CreateObject());
        cJSON_AddItemToObject(default_model, "named_ranges", cJSON_CreateObject());
        cJSON_AddItemToObject(default_model, "custom_colors", cJSON_CreateObject());
        cJSON_AddItemToObject(default_model, "soundscapes", cJSON_CreateObject());
        cJSON_AddItemToObject(default_model, "scene_settings", cJSON_CreateObject());
        cJSON_AddItemToObject(models, "Model", default_model);
        persistent_dict_set(lighting, "models", models);

        cJSON *current = cJSON_CreateString("Model");
        persistent_dict_set(lighting, "current_model", current);
        persistent_dict_save(lighting);
    }

    /* Seed sounds if file doesn't exist */
    persistent_dict_t *sounds = persistent_dict_open(STORAGE_SOUNDS_FILE);
    if (sounds && !persistent_dict_get(sounds, "sounds")) {
        cJSON *sounds_obj = cJSON_CreateObject();
        persistent_dict_set(sounds, "sounds", sounds_obj);
        persistent_dict_save(sounds);
    }

    ESP_LOGI(TAG, "Default settings seeded");
    return ESP_OK;
}

/* Argument passed to ip_flash_task(): a private copy of the IP address
 * string, since the background task outlives the boot_init() stack frame. */
typedef struct {
    char ip[16];
} ip_flash_task_arg_t;

/**
 * Background task: flash the onboard LED to report the last octet of the
 * device's IP address, three times over. Mirrors boot.py's
 * _flash_ip_last_octet()/_run_ip_flash_sequence(): the last octet is split
 * into hundreds/tens/ones digits, flashed red/green/blue respectively (1s
 * on, 1s off per flash, digits with value 0 skipped), with a 2s gap between
 * each of the 3 repeats.
 */
static void ip_flash_task(void *pvParameters)
{
    ip_flash_task_arg_t *arg = (ip_flash_task_arg_t *)pvParameters;

    esp_err_t ret = onboard_led_init(-1);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Onboard LED init failed, skipping IP flash sequence");
        free(arg);
        vTaskDelete(NULL);
        return;
    }

    const char *last_dot = strrchr(arg->ip, '.');
    int last_octet = last_dot ? atoi(last_dot + 1) : 0;
    int hundreds = last_octet / 100;
    int tens = (last_octet % 100) / 10;
    int ones = last_octet % 10;

    struct {
        int count;
        uint8_t r, g, b;
    } digit_colors[3] = {
        { hundreds, 255, 0, 0 },
        { tens, 0, 255, 0 },
        { ones, 0, 0, 255 },
    };

    for (int flash_set = 0; flash_set < 3; flash_set++) {
        for (int i = 0; i < 3; i++) {
            if (digit_colors[i].count == 0) {
                continue;
            }
            for (int n = 0; n < digit_colors[i].count; n++) {
                onboard_led_set(digit_colors[i].r, digit_colors[i].g, digit_colors[i].b);
                vTaskDelay(pdMS_TO_TICKS(1000));
                onboard_led_off();
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
        if (flash_set < 2) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }

    free(arg);
    vTaskDelete(NULL);
}

/**
 * Spawn ip_flash_task() as a background FreeRTOS task so it doesn't block
 * the rest of boot. Mirrors boot.py's _thread.start_new_thread(...) call.
 */
static void start_ip_flash_sequence(const char *ip_address)
{
    ip_flash_task_arg_t *arg = malloc(sizeof(ip_flash_task_arg_t));
    if (!arg) {
        ESP_LOGW(TAG, "Failed to allocate IP flash task argument");
        return;
    }

    strncpy(arg->ip, ip_address, sizeof(arg->ip) - 1);
    arg->ip[sizeof(arg->ip) - 1] = '\0';

    const char *last_dot = strrchr(arg->ip, '.');
    ESP_LOGI(TAG, "Flashing IP last octet: %s", last_dot ? last_dot + 1 : arg->ip);

    if (xTaskCreate(ip_flash_task, "ip_flash", 2560, arg, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Failed to create IP flash task");
        free(arg);
    }
}

/* Save hook: reports the estimated peak LED draw after any save to the
 * lighting or system settings. */
static void on_settings_saved(const char *filepath)
{
    if (strcmp(filepath, STORAGE_LIGHTING_SETTINGS_FILE) == 0 ||
        strcmp(filepath, STORAGE_SYSTEM_SETTINGS_FILE) == 0) {
        lighting_report_power_estimate();
    }
}

/* "Use without WiFi" on the setup page: the portal has released port 80,
 * so serve the normal web UI on the access point. Unknown paths (phone
 * connectivity probes) redirect to the home page rather than 404. */
static void start_web_ui_without_wifi(void)
{
    webserver_set_fallback_redirect(CAPTIVE_PORTAL_AP_URL);
    esp_err_t ret = webserver_start(DEFAULT_HTTP_PORT);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start web server without WiFi: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Web UI running without WiFi at " CAPTIVE_PORTAL_AP_URL);
    }
}

/*
 * Everything that depends on having a network connection: trying every
 * saved WiFi network, then either standing up mDNS/the web server (on
 * success) or the captive portal (on failure). Runs as its own task,
 * spawned from boot_init() *after* LEDs/audio/lighting/animation are
 * already running, so scenes keep playing through however long this takes
 * (up to ~20s per connect attempt) instead of the device sitting dark.
 *
 * The web server and the captive portal's own HTTP server both bind port
 * 80, so exactly one of them must run.
 */
static void wifi_and_web_task(void *arg)
{
    (void)arg;

    persistent_dict_t *sys_settings = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);
    cJSON *wifi_obj = persistent_dict_get(sys_settings, "wifi");
    cJSON *networks = json_get_array(wifi_obj, "networks");

    /* Resolve hostname (falls back to "lightmotron" if unset/empty), matching
     * boot.py's `_stored_hostname if _stored_hostname else "lightmotron"`. */
    cJSON *hostname_json = persistent_dict_get(sys_settings, "hostname");
    const char *hostname = DEFAULT_HOSTNAME;
    if (hostname_json && hostname_json->valuestring && strlen(hostname_json->valuestring) > 0) {
        hostname = hostname_json->valuestring;
    }

    /* Try every saved network (strongest visible match wins -- see
     * wifi_manager_connect_known()) rather than a single hardcoded
     * ssid/password, so any network this device has ever been given is
     * tried automatically. */
    bool wifi_connected = false;
    char connected_ssid[33] = "";
    if (cJSON_GetArraySize(networks) > 0) {
        esp_err_t ret = wifi_manager_init();
        if (ret == ESP_OK) {
            /* Set the DHCP/mDNS hostname before connecting, mirroring
             * boot.py's network.hostname() call which happens before
             * WIFIManager connects so it's used for the whole session. */
            wifi_manager_set_hostname(hostname);

            ret = wifi_manager_connect_known(networks, connected_ssid, sizeof(connected_ssid));
            if (ret == ESP_OK) {
                wifi_connected = true;
                ESP_LOGI(TAG, "WiFi connected to '%s'", connected_ssid);

                /* Set up mDNS */
                mdns_setup_init(hostname);

                /* Blink LED on connect if configured */
                cJSON *blink = cJSON_GetObjectItem(wifi_obj, "blink_on_connect");
                if (blink && cJSON_IsTrue(blink)) {
                    comms_blink_status_led(3, 100, 100);
                }
            }
        }
    }

    /* If WiFi failed (or nothing's saved yet), start the captive portal.
     * Lighting/animation are already running by this point regardless. */
    if (!wifi_connected) {
        ESP_LOGW(TAG, "WiFi not connected, starting captive portal");
        captive_portal_start();
        vTaskDelete(NULL);
        return;
    }

    /* Print hostname/IP info, mirroring boot.py's print() calls */
    const char *active_ip = wifi_manager_get_ip();
    ESP_LOGI(TAG, "Hostname: %s", hostname);
    ESP_LOGI(TAG, "Home URL (mDNS): http://%s.local/", hostname);
    ESP_LOGI(TAG, "Home URL (IP):   http://%s/", active_ip);

    /* Flash the onboard LED with the IP's last octet in the background,
     * mirroring boot.py's _run_ip_flash_sequence() thread. */
    start_ip_flash_sequence(active_ip);

    /* Check if IP needs to be announced (mirrors boot.py's
     * check_and_announce_ip() call). Audio is already initialized by now
     * (boot_init() did that before spawning this task), so the
     * announcement sound has a module to play through. */
    ip_announcement_check_and_announce();

    /* LEDs/audio/lighting were all initialized in boot_init() before this
     * task was even spawned, so it's already safe for a request to reach
     * any page/handler the moment the server starts. Routes were already
     * registered in boot_init() too -- only needs to happen once. Web
     * assets were already cached into RAM in boot_init() too, before
     * animation started -- see that call's comment for why it can't
     * happen here instead. */
    esp_err_t ret = webserver_start(DEFAULT_HTTP_PORT);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start web server: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Web server started on port %d", DEFAULT_HTTP_PORT);
    }

    vTaskDelete(NULL);
}

esp_err_t boot_init(void)
{
    esp_err_t ret;

    /* Log why the MCU restarted — distinguishes a true power-on from
     * brownout/watchdog/panic/soft resets when diagnosing unexpected
     * reboots or hangs (mirrors boot.py's reset-cause print). */
    ESP_LOGI(TAG, "Reset cause: %s", comms_reset_reason_name());

    /* Initialize NVS */
    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG, "NVS initialized");

    /* Seed random number generator */
    srand((unsigned int)esp_log_timestamp());

    /* Initialize LittleFS - two separate partitions (see partitions.csv):
     * "webassets" (www/templates, rebuilt and rewritten on every
     * `idf.py flash`) and "data" (user settings, never touched by
     * flashing). Keeping them separate means a normal code/asset deploy
     * can never wipe scenes/effects/colors/WiFi credentials/etc.
     *
     * Migrated from SPIFFS 2026-08-05 (see LITTLEFS_MIGRATION_NOTES.md) --
     * SPIFFS's garbage-collection pauses were repeatedly tripping the
     * interrupt watchdog during ordinary settings writes. base_path/
     * partition_label are unchanged so nothing else in the app needed to
     * change; only the on-flash format did. */
    esp_vfs_littlefs_conf_t webassets_conf = {
        .base_path = STORAGE_MOUNT_POINT,
        .partition_label = "webassets",
        .format_if_mount_failed = true,
    };
    ret = esp_vfs_littlefs_register(&webassets_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount webassets LittleFS (%s)", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "webassets LittleFS mounted");

    esp_vfs_littlefs_conf_t data_conf = {
        .base_path = DATA_MOUNT_POINT,
        .partition_label = "data",
        .format_if_mount_failed = true,
    };
    ret = esp_vfs_littlefs_register(&data_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount data LittleFS (%s)", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "data LittleFS mounted");

    /* Force LittleFS's janitorial work (metadata-pair compaction, orphan
     * cleanup, block-allocator population -- see lfs_fs_gc() in
     * managed_components/joltwallet__littlefs) here at boot, before
     * anything else touches either partition, instead of letting it
     * happen implicitly inside whatever write triggers it first. This is
     * the same lfs_dir_splittingcompact work that's been tripping the
     * interrupt watchdog during ordinary settings saves (see
     * LITTLEFS_MIGRATION_NOTES.md) -- running it here pays down any
     * accumulated compaction debt at boot, when nothing else is
     * contending for CPU/flash and a stall is easy to diagnose, instead
     * of mid-request. esp_littlefs doesn't expose lfs_fs_gc() itself, so
     * esp_littlefs_gc() (added to the vendored component alongside this
     * change) is a thin wrapper around it. Not fatal if it fails --
     * that just means the debt carries over to the next write, same as
     * before this existed. */
    uint32_t gc_start = esp_log_timestamp();
    ret = esp_littlefs_gc("data");
    ESP_LOGI(TAG, "data LittleFS gc: %s (%ums)", esp_err_to_name(ret),
             (unsigned)(esp_log_timestamp() - gc_start));

    gc_start = esp_log_timestamp();
    ret = esp_littlefs_gc("webassets");
    ESP_LOGI(TAG, "webassets LittleFS gc: %s (%ums)", esp_err_to_name(ret),
             (unsigned)(esp_log_timestamp() - gc_start));

    /* Route every later settings save through a task pinned to core 0 --
     * see json_helpers.c's writer-task comment for the crash this avoids.
     * Boot-time seeding below runs from app_main (core 0) either way. */
    ret = json_writer_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start JSON writer task (%s) -- saves will run on the caller's core",
                 esp_err_to_name(ret));
    }

    /* Seed defaults */
    ret = boot_seed_defaults();
    if (ret != ESP_OK) {
        return ret;
    }

    /* Re-check the peak LED draw whenever a setting that feeds into it is
     * saved: scenes, effects, filters, colours, named ranges, models, LED
     * strips, brightness and the power supply rating. */
    persistent_dict_set_save_hook(on_settings_saved);

    /* Register web routes now (doesn't accept connections yet -- just
     * builds the route table; wifi_and_web_task() starts the server once a
     * network decision is made, but the table only needs to exist once). */
    routes_register_all();
    captive_portal_set_offline_handler(start_web_ui_without_wifi);

    persistent_dict_t *sys_settings = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);

    /* Initialize LEDs */
    cJSON *neopixels = persistent_dict_get(sys_settings, "neopixels");
    if (neopixels && cJSON_IsArray(neopixels)) {
        leds_init_from_config(neopixels);
        ESP_LOGI(TAG, "LEDs initialized");
    }

    /* Restore the home-page brightness slider (0-100). */
    cJSON *brightness = persistent_dict_get(sys_settings, "brightness");
    if (cJSON_IsNumber(brightness)) {
        leds_set_brightness((float)brightness->valuedouble / 100.0f);
        ESP_LOGI(TAG, "Brightness restored to %d%%", (int)brightness->valuedouble);
    }

    /* Billboard (MAX7219 scrolling matrix) support is retained in
     * components/billboard/ for reference but is deliberately not
     * activated -- it's cruft from an old hardware configuration, not part
     * of the current build. Confirmed as a real (not just theoretical)
     * source of trouble: max7219_init()'s CS pin (default GPIO5) is
     * claimed as a driven-high GPIO output unconditionally, even when the
     * rest of its SPI config is invalid/unconfigured -- on a board where
     * that pin was also wired as a YX5200 audio module's UART RX line,
     * this silently broke every status query to that module (see
     * AUDIO_UART_CRASH_NOTES.md) despite billboard hardware not even being
     * present. Leaving this disabled avoids that whole class of conflict
     * regardless of what's left over in a device's persisted "billboard"
     * settings. */

    /* Initialize audio */
    cJSON *audio_players = persistent_dict_get(sys_settings, "audio_players");
    if (audio_players && cJSON_GetArraySize(audio_players) > 0) {
        audio_player_init_from_config(audio_players);
        cJSON *reset_on_boot = persistent_dict_get(sys_settings, "audio_reset_on_boot");
        if (reset_on_boot && cJSON_IsTrue(reset_on_boot)) {
            audio_player_reset_all();
        }
        cJSON *health = audio_player_check_health();
        if (health) cJSON_Delete(health);
        sound_manager_init();
        sound_manager_start_polling();
        ESP_LOGI(TAG, "Audio initialized");
    }

    /* Load all web assets into RAM so requests are served from memory and
     * never read flash once the server starts (see asset_cache.h). Must run
     * before animation_start(): the scan is dozens of flash reads, each of
     * which briefly disables interrupts/cache on BOTH cores, and overlapping
     * it with the running animation task tripped the interrupt watchdog. It
     * doesn't depend on WiFi, so it doesn't belong in wifi_and_web_task().
     *
     * First move any themes uploaded under the old location on the
     * webassets partition to /data/themes (see theme_migration.h), so the
     * cache picks them up from their new home. */
    theme_migration_run();
    asset_cache_init();
    {
        /* Version stamped into the pages image at build time; OTA compares
         * it with each release to decide whether the pages need updating. */
        size_t version_len = 0;
        ota_set_pages_version(asset_cache_get(STORAGE_MOUNT_POINT "/webassets_version.txt", &version_len));
    }
    ESP_LOGI(TAG, "Free internal RAM after asset cache: %u bytes (largest block %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    /* Initialize lighting system */
    lighting_init();
    ESP_LOGI(TAG, "Lighting system initialized");

    /* Activate whichever scene(s) are marked active_on_boot, or fall back
     * to an arbitrary single scene if none are marked -- matches
     * Lighting.__init__()'s boot-scene activation in lib/lighting/lighting.py.
     * Deliberately unconditional on network state: a scene/effect running
     * on the physical LEDs has nothing to do with whether anyone can reach
     * the device over WiFi yet. */
    lighting_activate_boot_scenes();

    /* Cache the peak-draw estimate for the status page. */
    lighting_update_power_estimate();

    /* Start animation */
    animation_start();
    ESP_LOGI(TAG, "Animation started (network connects in the background)");

    /* WiFi connect (trying every saved network) + whichever of the web
     * server/captive portal that resolves into runs in its own task from
     * here -- see wifi_and_web_task()'s comment. Scenes/animation above
     * are already live and aren't delayed by any of it, including the
     * up-to-~20-second-per-attempt connect timeout. */
    if (xTaskCreate(wifi_and_web_task, "wifi_web_task", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start wifi_and_web_task");
    }

    ESP_LOGI(TAG, "Boot complete");

    /* Diagnostic: print every allocated interrupt (CPU, shared/IRAM flags,
     * owning source) once all drivers are up. The settings-save watchdog
     * crashes were a shared interrupt storming on CPU1; this table shows
     * which peripheral owns that shared vector. */
    esp_intr_dump(NULL);

    return ESP_OK;
}
