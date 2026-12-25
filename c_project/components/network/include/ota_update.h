#ifndef OTA_UPDATE_H
#define OTA_UPDATE_H

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

/*
 * A release is a GitHub Release on the configured repository with up to two
 * assets (attached by build_c_release.ps1):
 *
 *   lightmotron-<tag>.bin         the app; written to the spare OTA slot
 *   lightmotron-<tag>-pages.img   the "webassets" LittleFS image (templates
 *                                 and www/); written over that partition
 *
 * The pages image carries its own version (webassets_version.txt, written
 * at build time), so a device can tell when its pages are older than its
 * firmware -- e.g. after an update from firmware that only knew about the
 * .bin -- and offer the pages on their own.
 */

/**
 * OTA update status information.
 */
typedef struct {
    bool update_available;      /* firmware_update || pages_update */
    bool firmware_update;       /* release has an app .bin and its tag != current_version */
    bool pages_update;          /* release has a pages image and its tag != pages_version */
    char current_version[48];   /* this firmware's version */
    char pages_version[48];     /* installed pages' version ("unknown" if they carry none) */
    char latest_version[48];    /* release tag, minus any leading v */
    char download_url[256];     /* app .bin */
    char pages_url[256];        /* pages image */
    size_t pages_size;          /* pages image size from the release listing */
} ota_update_info_t;

/**
 * Record the version of the installed pages (read from the asset cache at
 * boot by the caller, which owns that cache). NULL/"" means "unknown".
 */
void ota_set_pages_version(const char *version);

/**
 * Check the latest GitHub release. Populates info with version details.
 */
esp_err_t ota_check_for_update(ota_update_info_t *info);

/**
 * Check the release whose tag matches this firmware's own version, falling
 * back to the latest release when there is none. Used to restore missing
 * pages. Sets pages_update whenever that release has a pages image.
 */
esp_err_t ota_check_for_pages_recovery(ota_update_info_t *info);

/**
 * Install what `info` says is needed, then reboot.
 *
 * Order: the pages image is downloaded into PSRAM first (nothing changes if
 * that fails), then the app is written to the spare slot, then the pages
 * are written to flash and read back, then the device reboots. Returns only
 * on failure.
 */
esp_err_t ota_apply(const ota_update_info_t *info);

#endif /* OTA_UPDATE_H */
