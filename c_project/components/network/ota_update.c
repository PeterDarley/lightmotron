#include "ota_update.h"
#include "persistent_dict.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "ota_update";

#define GITHUB_API_LATEST_FMT "https://api.github.com/repos/%s/%s/releases/latest"
#define GITHUB_API_TAG_FMT    "https://api.github.com/repos/%s/%s/releases/tags/%s"
/* Release JSON with two assets (each carries a full uploader object) plus
 * release notes easily passes 8 KB; a truncated buffer fails to parse.
 * Over 4 KB, so it's allocated from PSRAM. */
#define OTA_HTTP_RESPONSE_CAPACITY 32768
/* esp_https_ota()'s TLS handshake + X.509 cert-bundle verification needs
 * meaningfully more stack depth than the 12KB webserver client_task stack
 * (webserver.c) was sized for -- that budget was validated against
 * template-render call depth, not TLS handshake depth. Run it on its own
 * dedicated task rather than whichever client_task happens to call
 * ota_apply(). This is a one-off task (never more than one OTA in
 * flight at a time), so there's no fragmentation-driven pressure to keep it
 * as tight as the concurrent client task pool. */
#define OTA_APPLY_TASK_STACK_SIZE 16384

#define PAGES_PARTITION_LABEL "webassets"
#define PAGES_ASSET_SUFFIX "-pages.img"

/* Defaults mirror web/views.py's _ota_repo_settings() fallback values */
#define DEFAULT_OTA_REPO_OWNER "PeterDarley"
#define DEFAULT_OTA_REPO_NAME "lightmotron"

/* Current firmware version (set at build time) */
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "0.0.0"
#endif

static char pages_version[48] = "unknown";

/* Versions compare without a leading v/V, so firmware built at tag "v1.2.0"
 * matches a release tagged "v1.2.0". */
static const char *strip_v(const char *version)
{
    return (version[0] == 'v' || version[0] == 'V') ? version + 1 : version;
}

void ota_set_pages_version(const char *version)
{
    snprintf(pages_version, sizeof(pages_version), "%s",
             (version && version[0]) ? strip_v(version) : "unknown");
    /* The file ends with a newline; drop trailing whitespace. */
    size_t len = strlen(pages_version);
    while (len > 0 && (pages_version[len - 1] == '\n' || pages_version[len - 1] == '\r' ||
                       pages_version[len - 1] == ' ')) {
        pages_version[--len] = '\0';
    }
    ESP_LOGI(TAG, "Firmware %s, pages %s", strip_v(FIRMWARE_VERSION), pages_version);
}

/**
 * Read repo_owner/repo_name from system_settings.ota, falling back to the
 * same defaults used by web/views.py's _ota_repo_settings().
 */
static void load_repo_settings(char *repo_owner, size_t owner_len, char *repo_name, size_t name_len)
{
    strncpy(repo_owner, DEFAULT_OTA_REPO_OWNER, owner_len - 1);
    repo_owner[owner_len - 1] = '\0';
    strncpy(repo_name, DEFAULT_OTA_REPO_NAME, name_len - 1);
    repo_name[name_len - 1] = '\0';

    persistent_dict_t *sys = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);
    cJSON *ota_settings = persistent_dict_get(sys, "ota");
    if (!ota_settings) {
        return;
    }

    cJSON *owner_json = cJSON_GetObjectItem(ota_settings, "repo_owner");
    if (owner_json && cJSON_IsString(owner_json) && owner_json->valuestring[0] != '\0') {
        strncpy(repo_owner, owner_json->valuestring, owner_len - 1);
        repo_owner[owner_len - 1] = '\0';
    }

    cJSON *name_json = cJSON_GetObjectItem(ota_settings, "repo_name");
    if (name_json && cJSON_IsString(name_json) && name_json->valuestring[0] != '\0') {
        strncpy(repo_name, name_json->valuestring, name_len - 1);
        repo_name[name_len - 1] = '\0';
    }
}

typedef struct {
    char *buffer;
    int size;
    int capacity;
} http_response_buffer_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_response_buffer_t *resp = (http_response_buffer_t *)evt->user_data;

    if (evt->event_id == HTTP_EVENT_ON_DATA && resp && resp->buffer) {
        int copy_len = evt->data_len;
        if (resp->size + copy_len >= resp->capacity) {
            copy_len = resp->capacity - resp->size - 1;
        }
        if (copy_len > 0) {
            memcpy(resp->buffer + resp->size, evt->data, copy_len);
            resp->size += copy_len;
            resp->buffer[resp->size] = '\0';
        }
    }

    return ESP_OK;
}

/**
 * Find the release's app and pages assets. The app is the first ".bin"
 * (the rule older firmware also uses, so a release stays installable by
 * it); the pages image ends in "-pages.img", which older firmware ignores.
 */
static void find_release_assets(const cJSON *release, ota_update_info_t *info,
                                bool *has_app, bool *has_pages)
{
    *has_app = false;
    *has_pages = false;

    cJSON *assets = cJSON_GetObjectItem(release, "assets");
    if (!cJSON_IsArray(assets)) {
        return;
    }

    cJSON *asset;
    cJSON_ArrayForEach(asset, assets) {
        cJSON *name = cJSON_GetObjectItem(asset, "name");
        cJSON *download_url = cJSON_GetObjectItem(asset, "browser_download_url");
        if (!cJSON_IsString(name) || !cJSON_IsString(download_url)) {
            continue;
        }

        const char *n = name->valuestring;
        size_t name_len = strlen(n);
        size_t pages_suffix_len = strlen(PAGES_ASSET_SUFFIX);

        if (!*has_app && name_len > 4 && strcmp(n + name_len - 4, ".bin") == 0) {
            snprintf(info->download_url, sizeof(info->download_url), "%s", download_url->valuestring);
            *has_app = true;
        } else if (!*has_pages && name_len > pages_suffix_len &&
                   strcmp(n + name_len - pages_suffix_len, PAGES_ASSET_SUFFIX) == 0) {
            snprintf(info->pages_url, sizeof(info->pages_url), "%s", download_url->valuestring);
            cJSON *size = cJSON_GetObjectItem(asset, "size");
            info->pages_size = cJSON_IsNumber(size) ? (size_t)size->valuedouble : 0;
            *has_pages = true;
        }
    }
}

/**
 * GET a release from the GitHub API and fill in info. *out_status gets the
 * HTTP status (404 = no such release). Network problems aren't errors --
 * info just says nothing is available.
 */
static esp_err_t fetch_release(const char *url, ota_update_info_t *info, int *out_status)
{
    *out_status = 0;

    http_response_buffer_t resp = {0};
    resp.buffer = malloc(OTA_HTTP_RESPONSE_CAPACITY);
    if (!resp.buffer) {
        ESP_LOGE(TAG, "OTA check: out of memory");
        return ESP_ERR_NO_MEM;
    }
    resp.capacity = OTA_HTTP_RESPONSE_CAPACITY;
    resp.buffer[0] = '\0';

    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event_handler,
        .user_data = &resp,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(resp.buffer);
        ESP_LOGE(TAG, "OTA check: failed to init HTTP client");
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "User-Agent", "lightmotron-ota");
    esp_http_client_set_header(client, "Accept", "application/vnd.github+json");

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    *out_status = status_code;

    if (err != ESP_OK || status_code != 200) {
        ESP_LOGW(TAG, "OTA check failed: err=%s status=%d (%s)", esp_err_to_name(err), status_code, url);
        free(resp.buffer);
        /* Not fatal -- leave update_available = false and let the caller retry later */
        return ESP_OK;
    }

    cJSON *release = cJSON_Parse(resp.buffer);
    free(resp.buffer);
    if (!release) {
        ESP_LOGW(TAG, "OTA check: failed to parse release JSON");
        return ESP_OK;
    }

    cJSON *tag = cJSON_GetObjectItem(release, "tag_name");
    const char *tag_str = cJSON_IsString(tag) ? tag->valuestring : "";
    snprintf(info->latest_version, sizeof(info->latest_version), "%s", strip_v(tag_str));

    bool has_app, has_pages;
    find_release_assets(release, info, &has_app, &has_pages);
    cJSON_Delete(release);

    if (tag_str[0]) {
        info->firmware_update = has_app && strcmp(info->latest_version, info->current_version) != 0;
        info->pages_update = has_pages && strcmp(info->latest_version, info->pages_version) != 0;
    }
    info->update_available = info->firmware_update || info->pages_update;

    ESP_LOGI(TAG, "OTA check: firmware=%s pages=%s latest=%s -> firmware_update=%d pages_update=%d",
             info->current_version, info->pages_version, info->latest_version,
             info->firmware_update, info->pages_update);
    return ESP_OK;
}

static void init_info(ota_update_info_t *info)
{
    memset(info, 0, sizeof(ota_update_info_t));
    snprintf(info->current_version, sizeof(info->current_version), "%s", strip_v(FIRMWARE_VERSION));
    snprintf(info->pages_version, sizeof(info->pages_version), "%s", pages_version);
}

/**
 * Check the configured GitHub repository's latest release for a newer
 * firmware build and/or pages image.
 *
 * NOTE: this is an architectural adaptation, not a line-for-line port of
 * lib/ota_update.py. The Python OTAUpdater syncs individual tracked files
 * from a git tree (appropriate for MicroPython, which runs interpreted
 * .py source from a filesystem). A compiled ESP-IDF firmware image can't
 * be patched file-by-file; the only sound equivalent is to flash whole
 * images (the app via ESP-IDF's OTA partition mechanism, the pages as a
 * whole LittleFS partition image) from GitHub's "latest release" API.
 */
esp_err_t ota_check_for_update(ota_update_info_t *info)
{
    if (!info) {
        return ESP_ERR_INVALID_ARG;
    }
    init_info(info);

    char repo_owner[64], repo_name[64], url[256];
    load_repo_settings(repo_owner, sizeof(repo_owner), repo_name, sizeof(repo_name));
    snprintf(url, sizeof(url), GITHUB_API_LATEST_FMT, repo_owner, repo_name);

    int status;
    return fetch_release(url, info, &status);
}

esp_err_t ota_check_for_pages_recovery(ota_update_info_t *info)
{
    if (!info) {
        return ESP_ERR_INVALID_ARG;
    }
    init_info(info);

    char repo_owner[64], repo_name[64], url[320];
    load_repo_settings(repo_owner, sizeof(repo_owner), repo_name, sizeof(repo_name));

    /* The release this firmware was built from (tag exactly as git
     * describe gave it, v prefix included). */
    snprintf(url, sizeof(url), GITHUB_API_TAG_FMT, repo_owner, repo_name, FIRMWARE_VERSION);
    int status;
    esp_err_t err = fetch_release(url, info, &status);
    if (err != ESP_OK) {
        return err;
    }

    if (status != 200 || !info->pages_url[0]) {
        /* A development build has no release of its own: take the latest
         * release whole, so app and pages match each other. */
        ESP_LOGI(TAG, "No release for %s; using the latest release", FIRMWARE_VERSION);
        init_info(info);
        snprintf(url, sizeof(url), GITHUB_API_LATEST_FMT, repo_owner, repo_name);
        err = fetch_release(url, info, &status);
        if (err != ESP_OK) {
            return err;
        }
    }

    /* Missing pages always need writing, whatever version they claim. */
    info->pages_update = info->pages_url[0] != '\0';
    info->update_available = info->firmware_update || info->pages_update;
    return ESP_OK;
}

/* Shared by both downloads. GitHub's releases/download/... URL 302-redirects
 * to objects.githubusercontent.com with a large signed URL (AWS-style query
 * string, often 1.5-2KB) in the Location header. Following it means building
 * a new request LINE for that long URL -- in the TX buffer (buffer_size_tx),
 * not the RX buffer (buffer_size); the default 512-byte TX buffer overflows.
 * Both are set generously here; >4KB each so the general allocator places
 * them in PSRAM (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096 in this project)
 * rather than competing with client-task stacks for internal RAM. */
static void download_http_config(esp_http_client_config_t *config, const char *url)
{
    memset(config, 0, sizeof(*config));
    config->url = url;
    config->timeout_ms = 30000;
    config->crt_bundle_attach = esp_crt_bundle_attach;
    config->buffer_size = 8192;
    config->buffer_size_tx = 8192;
}

/**
 * Download `url` (following redirects) into a new PSRAM buffer. Succeeds only
 * when the body is complete and exactly `expected_size` bytes (when known)
 * and fits in `max_size`. Caller frees *out_buf with heap_caps_free().
 */
static esp_err_t download_to_psram(const char *url, size_t expected_size, size_t max_size,
                                   uint8_t **out_buf, size_t *out_len)
{
    *out_buf = NULL;
    *out_len = 0;

    if (expected_size > max_size) {
        ESP_LOGE(TAG, "Pages image is %u bytes; the partition holds %u",
                 (unsigned)expected_size, (unsigned)max_size);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *buf = heap_caps_malloc(max_size, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "No PSRAM for a %u-byte pages buffer (largest free block %u)",
                 (unsigned)max_size, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t config;
    download_http_config(&config, url);
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        heap_caps_free(buf);
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "User-Agent", "lightmotron-ota");

    esp_err_t err = ESP_FAIL;
    int status = 0;
    int64_t content_length = -1;
    for (int attempt = 0; attempt < 6; attempt++) {
        err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            break;
        }
        content_length = esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            esp_http_client_flush_response(client, NULL);
            err = esp_http_client_set_redirection(client);
            if (err != ESP_OK) {
                break;
            }
            continue;
        }
        break;
    }

    size_t total = 0;
    if (err == ESP_OK && status != 200) {
        ESP_LOGE(TAG, "Pages download: HTTP %d", status);
        err = ESP_FAIL;
    } else if (err == ESP_OK) {
        while (true) {
            size_t room = max_size - total;
            if (room == 0) {
                /* Full: any further byte means the image is too big. */
                char extra;
                if (esp_http_client_read(client, &extra, 1) > 0) {
                    ESP_LOGE(TAG, "Pages image larger than the partition");
                    err = ESP_ERR_INVALID_SIZE;
                }
                break;
            }
            int n = esp_http_client_read(client, (char *)buf + total, room > 8192 ? 8192 : (int)room);
            if (n < 0) {
                err = ESP_FAIL;
                break;
            }
            if (n == 0) {
                break;
            }
            total += (size_t)n;
        }
        if (err == ESP_OK && !esp_http_client_is_complete_data_received(client)) {
            ESP_LOGE(TAG, "Pages download incomplete (%u bytes)", (unsigned)total);
            err = ESP_FAIL;
        }
        if (err == ESP_OK && content_length > 0 && (size_t)content_length != total) {
            ESP_LOGE(TAG, "Pages download: got %u of %lld bytes", (unsigned)total, (long long)content_length);
            err = ESP_FAIL;
        }
        if (err == ESP_OK && expected_size > 0 && total != expected_size) {
            ESP_LOGE(TAG, "Pages download: got %u bytes, release lists %u",
                     (unsigned)total, (unsigned)expected_size);
            err = ESP_FAIL;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        heap_caps_free(buf);
        return err;
    }

    *out_buf = buf;
    *out_len = total;
    return ESP_OK;
}

/* A LittleFS image's first block holds a superblock whose name tag reads
 * "littlefs" at byte 8. Anything else isn't a pages image. */
static bool looks_like_littlefs(const uint8_t *buf, size_t len)
{
    return len >= 16 && memcmp(buf + 8, "littlefs", 8) == 0;
}

/**
 * Overwrite the pages partition with `image`, 4 KB at a time (each erase/
 * write is short, and the task yields in between so the LED and audio work
 * keeps getting CPU), then read it all back to confirm.
 */
static esp_err_t write_pages_partition(const esp_partition_t *part, const uint8_t *image, size_t len)
{
    /* Nothing reads the pages from flash while running (they're all in the
     * RAM asset cache), but unmount anyway so no stray read or LittleFS
     * cache sees a half-written image. */
    esp_vfs_littlefs_unregister(PAGES_PARTITION_LABEL);

    const size_t sector = 4096;
    uint8_t *check = heap_caps_malloc(sector, MALLOC_CAP_SPIRAM);
    if (!check) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = ESP_OK;
    for (size_t off = 0; off < part->size && err == ESP_OK; off += sector) {
        err = esp_partition_erase_range(part, off, sector);
        if (err == ESP_OK && off < len) {
            size_t chunk = (len - off) < sector ? (len - off) : sector;
            err = esp_partition_write(part, off, image + off, chunk);
        }
        vTaskDelay(1);
    }

    for (size_t off = 0; off < len && err == ESP_OK; off += sector) {
        size_t chunk = (len - off) < sector ? (len - off) : sector;
        err = esp_partition_read(part, off, check, chunk);
        if (err == ESP_OK && memcmp(check, image + off, chunk) != 0) {
            ESP_LOGE(TAG, "Pages read-back mismatch at offset %u", (unsigned)off);
            err = ESP_FAIL;
        }
        if ((off / sector) % 16 == 0) {
            vTaskDelay(1);
        }
    }

    heap_caps_free(check);
    return err;
}

typedef struct {
    ota_update_info_t info;
    esp_err_t result;
    SemaphoreHandle_t done;
} ota_apply_task_args_t;

static void ota_apply_task(void *pvParameters)
{
    ota_apply_task_args_t *args = (ota_apply_task_args_t *)pvParameters;
    const ota_update_info_t *info = &args->info;
    esp_err_t ret = ESP_OK;

    uint8_t *pages = NULL;
    size_t pages_len = 0;
    const esp_partition_t *pages_part = NULL;

    /* 1. Pages into PSRAM. Nothing on the device has changed yet, so any
     *    failure here leaves it exactly as it was. */
    if (info->pages_update) {
        pages_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                              PAGES_PARTITION_LABEL);
        if (!pages_part) {
            ESP_LOGE(TAG, "No '%s' partition", PAGES_PARTITION_LABEL);
            ret = ESP_ERR_NOT_FOUND;
            goto fail;
        }
        ESP_LOGI(TAG, "Downloading pages: %s", info->pages_url);
        ret = download_to_psram(info->pages_url, info->pages_size, pages_part->size, &pages, &pages_len);
        if (ret != ESP_OK) {
            goto fail;
        }
        if (!looks_like_littlefs(pages, pages_len)) {
            ESP_LOGE(TAG, "Downloaded pages image isn't a LittleFS image");
            ret = ESP_ERR_INVALID_RESPONSE;
            goto fail;
        }
        ESP_LOGI(TAG, "Pages downloaded (%u bytes)", (unsigned)pages_len);
    }

    /* 2. App into the spare slot. esp_https_ota() switches the boot slot
     *    only once the whole image has been written and verified, so a
     *    failure here also leaves the device as it was. */
    if (info->firmware_update) {
        ESP_LOGI(TAG, "Starting firmware OTA from: %s", info->download_url);
        esp_http_client_config_t config;
        download_http_config(&config, info->download_url);
        esp_https_ota_config_t ota_config = {
            .http_config = &config,
        };
        ret = esp_https_ota(&ota_config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Firmware OTA failed: %s", esp_err_to_name(ret));
            goto fail;
        }
        ESP_LOGI(TAG, "Firmware written");
    }

    /* 3. Pages onto flash. This is the only step that can leave something
     *    half-done (a power cut mid-write). If it does, the pages
     *    partition won't mount at the next boot, gets reformatted empty,
     *    and the home page shows the built-in recovery page instead. */
    if (pages) {
        ESP_LOGI(TAG, "Writing pages to the '%s' partition...", PAGES_PARTITION_LABEL);
        ret = write_pages_partition(pages_part, pages, pages_len);
        heap_caps_free(pages);
        pages = NULL;
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Writing pages failed: %s -- rebooting to the recovery page",
                     esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "Pages written and verified");
        }
    }

    ESP_LOGI(TAG, "Update installed, rebooting...");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart(); /* never returns */

fail:
    if (pages) {
        heap_caps_free(pages);
    }
    {
        UBaseType_t stack_left_words = uxTaskGetStackHighWaterMark(NULL);
        ESP_LOGI(TAG, "OTA task stack headroom: %u bytes",
                 (unsigned)(stack_left_words * sizeof(StackType_t)));
    }
    args->result = ret;
    xSemaphoreGive(args->done);
    vTaskDelete(NULL);
}

esp_err_t ota_apply(const ota_update_info_t *info)
{
    if (!info || (!info->firmware_update && !info->pages_update)) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Static to keep it off the caller's stack; only one update runs at a
     * time. */
    static ota_apply_task_args_t args;
    /* Without an otadata partition the new app can be written but the
     * device can't be told to boot it (esp_ota_set_boot_partition fails
     * with "not found otadata" after the whole download). Partition tables
     * before 2026-12-25 lacked it; the only fix is a USB flash with the
     * current partitions.csv. Fail before downloading anything. */
    if (info->firmware_update &&
        !esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL)) {
        ESP_LOGE(TAG, "No otadata partition: this device's partition table predates OTA support");
        return ESP_ERR_NOT_SUPPORTED;
    }

    static bool in_progress = false;
    if (in_progress) {
        return ESP_ERR_INVALID_STATE;
    }
    in_progress = true;

    memset(&args, 0, sizeof(args));
    args.info = *info;
    args.done = xSemaphoreCreateBinary();
    if (!args.done) {
        in_progress = false;
        return ESP_ERR_NO_MEM;
    }

    /* Pinned to core 0, the core settings saves already write flash from
     * (see json_helpers.c's writer-task comment for the crash that
     * avoids). */
    if (xTaskCreatePinnedToCore(ota_apply_task, "ota_apply", OTA_APPLY_TASK_STACK_SIZE,
                                &args, 4, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to spawn OTA apply task");
        vSemaphoreDelete(args.done);
        in_progress = false;
        return ESP_ERR_NO_MEM;
    }

    /* Block until the task fails (on success the device reboots and this
     * never returns) -- keeps the synchronous return-value contract. */
    xSemaphoreTake(args.done, portMAX_DELAY);
    vSemaphoreDelete(args.done);
    in_progress = false;
    return args.result;
}
