#include "asset_cache.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "asset_cache";

/* The webassets partition is mounted here. It holds only templates + www
 * (the "data" settings partition is a separate mount at /data), so every
 * file under this root is a servable asset worth caching. */
#define ASSET_MOUNT "/spiffs"
/* Built-in assets (~90 files today) plus uploaded themes. The table lives in
 * PSRAM (allocated in asset_cache_init), so its size costs no internal RAM. */
#define ASSET_MAX_FILES 256
#define ASSET_MAX_PATH 160

typedef struct {
    char path[ASSET_MAX_PATH]; /* full VFS path, e.g. /spiffs/templates/home.html; "" = empty slot */
    char *data;                /* NUL-terminated file contents */
    size_t size;               /* byte length (excluding the terminator) */
} asset_entry_t;

static asset_entry_t *entries = NULL;
static int entry_count = 0; /* slots in use or emptied, i.e. the iteration bound */
static bool initialized = false;
static SemaphoreHandle_t cache_lock = NULL;

/* Buffers of replaced/removed files. A response may still be sending one
 * (static_files.c hands the cache buffer straight to the socket writer), so
 * they are freed only once they have been retired for ASSET_CACHE_RETIRE_MS. */
#define RETIRED_MAX 16
static struct {
    char *data;
    TickType_t retired_at;
} retired[RETIRED_MAX];

static void lock(void)
{
    if (cache_lock) xSemaphoreTake(cache_lock, portMAX_DELAY);
}

static void unlock(void)
{
    if (cache_lock) xSemaphoreGive(cache_lock);
}

/* Caller holds the lock. */
static void retire_buffer(char *data)
{
    if (!data) return;
    TickType_t now = xTaskGetTickCount();
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < RETIRED_MAX; i++) {
        if (retired[i].data &&
            (now - retired[i].retired_at) >= pdMS_TO_TICKS(ASSET_CACHE_RETIRE_MS)) {
            heap_caps_free(retired[i].data);
            retired[i].data = NULL;
        }
        if (!retired[i].data && slot < 0) slot = i;
        if (retired[i].data && (now - retired[i].retired_at) > (now - retired[oldest].retired_at)) {
            oldest = i;
        }
    }
    if (slot < 0) {
        /* All 16 retired in the last few minutes: free the oldest one. */
        heap_caps_free(retired[oldest].data);
        slot = oldest;
    }
    retired[slot].data = data;
    retired[slot].retired_at = now;
}

/* Caller holds the lock. Returns the entry for full_path, or NULL. */
static asset_entry_t *find_entry(const char *full_path)
{
    for (int i = 0; i < entry_count; i++) {
        if (entries[i].path[0] && strcmp(entries[i].path, full_path) == 0) {
            return &entries[i];
        }
    }
    return NULL;
}

/* Caller holds the lock. Returns an empty slot (reusing a removed one
 * first), or NULL if the table is full. */
static asset_entry_t *new_entry(const char *full_path)
{
    asset_entry_t *entry = NULL;
    for (int i = 0; i < entry_count; i++) {
        if (!entries[i].path[0]) { entry = &entries[i]; break; }
    }
    if (!entry) {
        if (entry_count >= ASSET_MAX_FILES) return NULL;
        entry = &entries[entry_count++];
    }
    strncpy(entry->path, full_path, sizeof(entry->path) - 1);
    entry->path[sizeof(entry->path) - 1] = '\0';
    return entry;
}

/* Read one file fully into a freshly allocated, NUL-terminated buffer and
 * register it. Returns true on success. */
static bool cache_one_file(const char *full_path)
{
    if (entry_count >= ASSET_MAX_FILES) {
        ESP_LOGW(TAG, "Cache full (%d files), skipping %s", ASSET_MAX_FILES, full_path);
        return false;
    }
    if (strlen(full_path) >= ASSET_MAX_PATH) {
        ESP_LOGW(TAG, "Path too long, skipping %s", full_path);
        return false;
    }

    FILE *f = fopen(full_path, "r");
    if (!f) {
        return false;
    }

    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (file_size < 0) {
        fclose(f);
        return false;
    }

    /* Force PSRAM regardless of size. Plain malloc() would honor
     * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL and pin every buffer under that
     * threshold (4KB in this project) to internal DRAM -- with ~100+ small
     * template/CSS/JS files that starves the internal RAM client-task
     * stacks need (xTaskCreate stacks can't live in PSRAM), causing
     * "Failed to spawn client task" under load. */
    char *buf = heap_caps_malloc((size_t)file_size + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "Out of memory caching %s (%ld bytes)", full_path, file_size);
        fclose(f);
        return false;
    }

    size_t read = fread(buf, 1, (size_t)file_size, f);
    fclose(f);
    buf[read] = '\0';

    lock();
    asset_entry_t *entry = new_entry(full_path);
    if (entry) {
        entry->data = buf;
        entry->size = read;
    }
    unlock();
    if (!entry) {
        heap_caps_free(buf);
        return false;
    }
    return true;
}

/* Recursively walks dir_path, caching every regular file found at any depth.
 * Unlike SPIFFS (a flat filesystem where "templates/home.html" was always
 * one literal filename with no real directory objects, so a single
 * non-recursive readdir on the mount root used to reach everything),
 * LittleFS has genuine directories -- "templates" and "www" are real DT_DIR
 * entries under the mount root, with their contents only visible one level
 * down. d_type is used as a fast-path hint but stat() is the authoritative
 * check, since not every VFS driver populates d_type reliably. */
static void scan_directory(const char *dir_path, size_t *total_bytes, bool must_exist)
{
    DIR *dir = opendir(dir_path);
    if (!dir) {
        if (must_exist) ESP_LOGW(TAG, "Failed to open %s", dir_path);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

        char full_path[ASSET_MAX_PATH];
        int n = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || n >= (int)sizeof(full_path)) {
            ESP_LOGW(TAG, "Path too long, skipping: %s", ent->d_name);
            continue;
        }

        struct stat st;
        if (stat(full_path, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            scan_directory(full_path, total_bytes, true);
            continue;
        }

        size_t size = 0;
        if (cache_one_file(full_path) && asset_cache_get(full_path, &size)) {
            *total_bytes += size;
        }
    }
    closedir(dir);
}

void asset_cache_init(void)
{
    if (initialized) {
        return;
    }
    initialized = true;

    entries = heap_caps_calloc(ASSET_MAX_FILES, sizeof(asset_entry_t), MALLOC_CAP_SPIRAM);
    if (!entries) {
        ESP_LOGE(TAG, "Out of memory for the asset table; assets will be served from flash");
        return;
    }
    cache_lock = xSemaphoreCreateMutex();

    size_t total_bytes = 0;
    scan_directory(ASSET_MOUNT, &total_bytes, true);
    /* Uploaded themes; the directory doesn't exist until the first upload. */
    scan_directory(ASSET_USER_THEMES_DIR, &total_bytes, false);
    if (entry_count == 0) {
        ESP_LOGE(TAG, "No assets cached under %s; assets will be served from flash (or 404)", ASSET_MOUNT);
    }

    ESP_LOGI(TAG, "Cached %d asset(s), %u bytes total", entry_count, (unsigned)total_bytes);
}

const char *asset_cache_get(const char *full_path, size_t *out_size)
{
    if (!full_path || !entries) {
        return NULL;
    }
    const char *data = NULL;
    lock();
    asset_entry_t *entry = find_entry(full_path);
    if (entry) {
        if (out_size) *out_size = entry->size;
        data = entry->data;
    }
    unlock();
    return data;
}

bool asset_cache_put(const char *full_path, const void *data, size_t size)
{
    if (!full_path || !entries || strlen(full_path) >= ASSET_MAX_PATH) {
        return false;
    }
    char *buf = heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "Out of memory caching %s (%u bytes)", full_path, (unsigned)size);
        return false;
    }
    if (size) memcpy(buf, data, size);
    buf[size] = '\0';

    lock();
    asset_entry_t *entry = find_entry(full_path);
    if (entry) {
        retire_buffer(entry->data);
    } else {
        entry = new_entry(full_path);
    }
    if (entry) {
        entry->data = buf;
        entry->size = size;
    }
    unlock();

    if (!entry) {
        ESP_LOGW(TAG, "Cache full (%d files), not caching %s", ASSET_MAX_FILES, full_path);
        heap_caps_free(buf);
        return false;
    }
    return true;
}

void asset_cache_remove(const char *full_path)
{
    if (!full_path || !entries) {
        return;
    }
    lock();
    asset_entry_t *entry = find_entry(full_path);
    if (entry) {
        retire_buffer(entry->data);
        entry->data = NULL;
        entry->size = 0;
        entry->path[0] = '\0';
    }
    unlock();
}

int asset_cache_count(void)
{
    return entry_count;
}

const char *asset_cache_path_at(int index)
{
    if (index < 0 || index >= entry_count || !entries[index].path[0]) {
        return NULL;
    }
    return entries[index].path;
}
