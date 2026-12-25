#include "views.h"
#include "webserver.h"
#include "persistent_dict.h"
#include "asset_cache.h"
#include "lighting.h"
#include "cJSON.h"

#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <sys/stat.h>

/* Adds `key` to ctx holding an upper-cased, dash-to-space copy of `value`
 * (e.g. "event-horizon" -> "EVENT HORIZON") for display in the title/
 * header -- the template engine has no filter syntax (no `{{ x|upper }}`)
 * so this has to happen on the C side rather than in the template. */
static void add_uppercase_string(cJSON *ctx, const char *key, const char *value)
{
    char upper[128];
    size_t i = 0;
    for (; value[i] != '\0' && i < sizeof(upper) - 1; i++) {
        upper[i] = value[i] == '-' ? ' ' : (char)toupper((unsigned char)value[i]);
    }
    upper[i] = '\0';
    cJSON_AddStringToObject(ctx, key, upper);
}

cJSON *build_global_context(void)
{
    cJSON *ctx = cJSON_CreateObject();

    persistent_dict_t *sys_store = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);

    /* Theme. Mirrors web/context_processors.py's _theme_processor(): the
     * stored "theme" value is already a full filename with a ".css"
     * extension (see ThemeView.post()/_theme_response() in web/views.py),
     * and an unset/empty theme means "no theme CSS link at all" - there is
     * no on-disk "default.css" to fall back to, so theme_css must be an
     * empty string in that case (matching the template's
     * `{% if theme_css %}` guard in templates/base/imports.html). */
    /* Favicon. A theme can ship themes/<name>.svg next to its stylesheet
     * (themes/nautilus.css -> themes/nautilus.svg); otherwise the default
     * /favicon.svg is used. Checked here so the page links to a file that
     * exists. */
    char favicon_href[128];
    snprintf(favicon_href, sizeof(favicon_href), "/favicon.svg");

    if (sys_store) {
        cJSON *current_theme = persistent_dict_get_dup(sys_store, "theme");
        if (current_theme && current_theme->valuestring && strlen(current_theme->valuestring) > 0) {
            cJSON_AddStringToObject(ctx, "theme", current_theme->valuestring);

            char theme_css[128];
            snprintf(theme_css, sizeof(theme_css), "themes/%s", current_theme->valuestring);
            cJSON_AddStringToObject(ctx, "theme_css", theme_css);

            char theme_path[136];
            snprintf(theme_path, sizeof(theme_path), "/%s", theme_css);
            cJSON_AddStringToObject(ctx, "theme_css_path", theme_path);

            /* themes/<stem>.svg, where <stem> is the theme name without ".css" */
            char stem[96];
            snprintf(stem, sizeof(stem), "%s", current_theme->valuestring);
            size_t stem_len = strlen(stem);
            if (stem_len > 4 && strcmp(stem + stem_len - 4, ".css") == 0) {
                stem[stem_len - 4] = '\0';
            }
            /* Looked up in the in-RAM asset cache (uploaded themes first,
             * then built-in), never on flash: flash reads are slow and block
             * the LED interrupt on the other core (see the interrupt-watchdog
             * notes in asset_cache.h). */
            char icon_user[192], icon_builtin[192];
            snprintf(icon_user, sizeof(icon_user), "%s/%s.svg", ASSET_USER_THEMES_DIR, stem);
            snprintf(icon_builtin, sizeof(icon_builtin), "%s/%s.svg", ASSET_BUILTIN_THEMES_DIR, stem);
            if (asset_cache_get(icon_user, NULL) || asset_cache_get(icon_builtin, NULL)) {
                snprintf(favicon_href, sizeof(favicon_href), "/themes/%s.svg", stem);
            }
        } else {
            cJSON_AddStringToObject(ctx, "theme", "");
            cJSON_AddStringToObject(ctx, "theme_css", "");
            cJSON_AddStringToObject(ctx, "theme_css_path", "");
        }
        cJSON_Delete(current_theme);

        /* Hostname. hostname_upper is a separate context key (not an
         * in-place change to "hostname") so pages that display/edit the
         * real, as-stored value (system_settings.html, status.html, ...)
         * are unaffected -- it exists purely for the header/title's
         * all-caps display. */
        cJSON *hostname = persistent_dict_get_dup(sys_store, "hostname");
        if (hostname && hostname->valuestring) {
            cJSON_AddStringToObject(ctx, "hostname", hostname->valuestring);
            add_uppercase_string(ctx, "hostname_upper", hostname->valuestring);
        } else {
            cJSON_AddStringToObject(ctx, "hostname", "lightmotron");
            add_uppercase_string(ctx, "hostname_upper", "lightmotron");
        }
        cJSON_Delete(hostname);
    } else {
        cJSON_AddStringToObject(ctx, "theme", "");
        cJSON_AddStringToObject(ctx, "theme_css", "");
        cJSON_AddStringToObject(ctx, "theme_css_path", "");
        cJSON_AddStringToObject(ctx, "hostname", "lightmotron");
        add_uppercase_string(ctx, "hostname_upper", "lightmotron");
    }

    /* Current model name */
    cJSON_AddStringToObject(ctx, "current_model", lighting_get_current_model());

    /* Favicon for base/base_head.html (theme icon, or the default). */
    cJSON_AddStringToObject(ctx, "favicon_href", favicon_href);

    return ctx;
}
