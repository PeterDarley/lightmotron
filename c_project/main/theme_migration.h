#ifndef THEME_MIGRATION_H
#define THEME_MIGRATION_H

/**
 * Move theme files a user uploaded under the old location
 * (/spiffs/www/themes, on the webassets partition) to ASSET_USER_THEMES_DIR
 * (/data/themes) so pages updates and reflashing can no longer erase them.
 *
 * Firmware before this change saved uploads next to the built-in themes.
 * Anything in /spiffs/www/themes (or its fonts/ folder) that isn't in this
 * build's built-in list (generated from www/themes at build time) is treated
 * as an upload. A file with the same name as a built-in can't be told apart
 * from it, so it is left alone.
 *
 * Call at boot, after both LittleFS partitions are mounted and before
 * asset_cache_init(), while nothing else is touching flash. Each file is
 * copied to a temporary name, checked, renamed into place, and only then
 * deleted from the old location, so an interrupted move is simply redone at
 * the next boot. Does nothing once no uploads are left in the old location.
 */
void theme_migration_run(void);

#endif /* THEME_MIGRATION_H */
