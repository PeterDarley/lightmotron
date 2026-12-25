#include "theme_migration.h"
#include "asset_cache.h"
#include "builtin_themes.h"

#include "esp_log.h"

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "theme_migration";

#define MAX_CANDIDATES 64
#define COPY_CHUNK 4096

static bool is_builtin(const char *rel_path)
{
    for (int i = 0; BUILTIN_THEME_FILES[i]; i++) {
        if (strcmp(BUILTIN_THEME_FILES[i], rel_path) == 0) return true;
    }
    return false;
}

/* Copy src to dst via dst.tmp; true only if every byte was copied. */
static bool copy_file(const char *src, const char *dst, long expected_size)
{
    char tmp[208];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);

    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return false;
    }

    char *buf = malloc(COPY_CHUNK);
    bool ok = buf != NULL;
    long total = 0;
    while (ok) {
        size_t n = fread(buf, 1, COPY_CHUNK, in);
        if (n == 0) {
            ok = !ferror(in);
            break;
        }
        if (fwrite(buf, 1, n, out) != n) ok = false;
        total += (long)n;
    }
    free(buf);
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (ok && total != expected_size) ok = false;

    if (ok) {
        remove(dst);
        ok = (rename(tmp, dst) == 0);
    }
    if (!ok) remove(tmp);
    return ok;
}

/* Collect the regular files directly in dir whose path relative to the
 * themes folder (rel_prefix + name) isn't a built-in. Names are collected
 * first and moved afterwards, so the directory isn't changed mid-readdir. */
static int collect_uploads(const char *dir, const char *rel_prefix,
                           char **out, int count)
{
    DIR *d = opendir(dir);
    if (!d) return count;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < MAX_CANDIDATES) {
        if (ent->d_name[0] == '.') continue;
        char rel[128];
        int n = snprintf(rel, sizeof(rel), "%s%s", rel_prefix, ent->d_name);
        if (n <= 0 || n >= (int)sizeof(rel)) continue;

        char full[200];
        snprintf(full, sizeof(full), "%s/%s", ASSET_BUILTIN_THEMES_DIR, rel);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (is_builtin(rel)) continue;

        out[count++] = strdup(rel);
    }
    closedir(d);
    return count;
}

void theme_migration_run(void)
{
    char *uploads[MAX_CANDIDATES];
    int count = collect_uploads(ASSET_BUILTIN_THEMES_DIR, "", uploads, 0);
    count = collect_uploads(ASSET_BUILTIN_THEMES_DIR "/fonts", "fonts/", uploads, count);
    if (count == 0) return;

    ESP_LOGI(TAG, "Moving %d uploaded theme file(s) to %s", count, ASSET_USER_THEMES_DIR);

    struct stat st;
    if (stat(ASSET_USER_THEMES_DIR, &st) != 0) mkdir(ASSET_USER_THEMES_DIR, 0755);
    if (stat(ASSET_USER_THEMES_FONTS_DIR, &st) != 0) mkdir(ASSET_USER_THEMES_FONTS_DIR, 0755);

    int moved = 0;
    for (int i = 0; i < count; i++) {
        char src[200], dst[200];
        snprintf(src, sizeof(src), "%s/%s", ASSET_BUILTIN_THEMES_DIR, uploads[i]);
        snprintf(dst, sizeof(dst), "%s/%s", ASSET_USER_THEMES_DIR, uploads[i]);

        if (stat(src, &st) == 0 && copy_file(src, dst, (long)st.st_size)) {
            remove(src);
            moved++;
            ESP_LOGI(TAG, "Moved %s", uploads[i]);
        } else {
            /* Left in place; the next boot tries again. */
            ESP_LOGE(TAG, "Failed to move %s", uploads[i]);
        }
        free(uploads[i]);
    }
    ESP_LOGI(TAG, "Moved %d of %d uploaded theme file(s)", moved, count);
}
