#ifndef ASSET_CACHE_H
#define ASSET_CACHE_H

#include <stddef.h>
#include <stdbool.h>

/* User-uploaded theme stylesheets and fonts. They live on the "data"
 * partition, not on webassets, because webassets is replaced wholesale by
 * `idf.py flash` and by OTA pages updates -- anything uploaded there was
 * lost. Served at /themes/... ahead of the built-in www/themes files (see
 * static_files.c), and cached in RAM alongside them. */
#define ASSET_USER_THEMES_DIR "/data/themes"
#define ASSET_USER_THEMES_FONTS_DIR "/data/themes/fonts"
#define ASSET_BUILTIN_THEMES_DIR "/spiffs/www/themes"

/**
 * In-RAM cache of the webassets LittleFS partition (templates + static
 * files) -- LittleFS as of 2026-08-05 (LITTLEFS_MIGRATION_NOTES.md), SPIFFS
 * before that.
 *
 * WHY: rendering a page reads its template files from flash on every
 * request, and each such read runs esp_flash_read(), which disables the
 * flash cache on both CPU cores for the duration. If a UART TX interrupt
 * fires during that window it deadlocks against the flash coordination on
 * the other core, and the interrupt watchdog resets the chip (observed on
 * /setup, which pulls in 9+ templates per render -- an early instance of
 * the same class of interrupt-watchdog panic that later showed up in
 * settings-save flash writes and motivated the LittleFS migration). Loading
 * every asset into RAM once at boot - when nothing else is running yet -
 * means requests are served from memory and never touch flash, closing
 * that window.
 */

/**
 * Populate the cache by reading every file on the webassets partition
 * (mounted at /spiffs), plus the uploaded themes under
 * ASSET_USER_THEMES_DIR, into RAM. Call once at boot, AFTER both LittleFS
 * mounts and BEFORE the web server starts. Safe to call again (no-op if
 * already initialized).
 */
void asset_cache_init(void);

/**
 * Look up a cached file by its full VFS path (e.g. "/spiffs/templates/home.html").
 * On hit, returns a pointer to the file's contents (NUL-terminated, so it is
 * also usable as a C string for text assets) and writes the byte length to
 * *out_size. Returns NULL on miss. The returned buffer is owned by the cache
 * - do not free it. It stays valid for the lifetime of the program unless
 * the file is replaced or removed with asset_cache_put()/asset_cache_remove(),
 * in which case it is still kept for at least ASSET_CACHE_RETIRE_MS so a
 * response that is still sending it is not cut off.
 */
const char *asset_cache_get(const char *full_path, size_t *out_size);

#define ASSET_CACHE_RETIRE_MS (5 * 60 * 1000)

/**
 * Add a file to the cache at runtime, or replace it if `full_path` is already
 * cached. `data` is copied (into PSRAM). For files written after boot, e.g.
 * theme uploads, so they are served without a reboot and without a flash
 * read. Returns false if out of memory or the cache is full.
 */
bool asset_cache_put(const char *full_path, const void *data, size_t size);

/**
 * Drop a file from the cache (after deleting it on flash). No-op if absent.
 */
void asset_cache_remove(const char *full_path);

/**
 * Number of cached files -- for iterating with asset_cache_path_at() below.
 */
int asset_cache_count(void);

/**
 * Full VFS path of the cached file at `index` (0 <= index < asset_cache_count()).
 * Returns NULL if out of range or if that slot is empty (its file was
 * removed with asset_cache_remove()). Lets callers enumerate cached files (e.g. to
 * list files matching a directory prefix) without touching flash -- see
 * list_theme_files() in views_system.c, which used to opendir()/readdir()
 * directly on the live filesystem for this and hit the same interrupt-
 * watchdog panic this cache exists to prevent.
 */
const char *asset_cache_path_at(int index);

#endif /* ASSET_CACHE_H */
