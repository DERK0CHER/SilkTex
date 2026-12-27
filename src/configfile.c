/*
 * SilkTex - Modern LaTeX Editor
 * Copyright (C) 2026 Bela Georg Barthelmes
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "configfile.h"
#include "constants.h"
#include "utils.h"
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

static const gchar default_config[] =
    "[General]\n"
    "config_version = " C_PACKAGE_VERSION "\n"
    "\n"
    "[Interface]\n"
    "mainwindow_w = 1200\n"
    "mainwindow_h = 800\n"
    "mainwindow_max = false\n"
    "# Application theme: follow, light, or dark.\n"
    "# 'follow' mirrors the desktop's current preference (GNOME dark style).\n"
    "theme = follow\n"
    "\n"
    "[Editor]\n"
    "# auto = Color scheme follows the theme above (Gruvbox / Lights out).\n"
    "# Or set a GtkSourceView scheme id from Preferences → Color scheme.\n"
    "style_scheme = auto\n"
    "style_scheme_light = silktex-gruvbox-light\n"
    "style_scheme_dark = silktex-gruvbox-dark\n"
    "font = Monospace 14\n"
    "line_numbers = true\n"
    "highlighting = true\n"
    "textwrapping = true\n"
    "wordwrapping = true\n"
    "tabwidth = 4\n"
    "spaces_instof_tabs = false\n"
    "autoindentation = true\n"
    "\n"
    "[Preview]\n"
    "zoom = 1.0\n"
    "autosync = false\n"
    "\n"
    "[Compile]\n"
    "typesetter = pdflatex\n"
    "auto_compile = true\n"
    "timer = 1\n"
    "shellescape = false\n"
    "synctex = true\n"
    "\n"
    "[File]\n"
    "autosaving = true\n"
    "autosave_timer = 10\n"
    "autoexport = false\n"
    "\n"
    "[Spelling]\n"
    "enabled = false\n"
    "language = en_US\n"
    "\n"
    "[Snippets]\n"
    "# Two modifier keys combined with each snippet's single-letter accelerator\n"
    "# to form its shortcut. Valid values: Shift, Control, Alt, Super.\n"
    "# Leave empty to disable a modifier slot (e.g. only one modifier).\n"
    "modifier1 = Shift\n"
    "modifier2 = Alt\n";

static GKeyFile *key_file = NULL;
static gchar *conf_filepath = NULL;
/* Cache for config_get_string: avoids leaking the gchar* returned by
 * g_key_file_get_string on every call.  Keyed by "group\x01key". */
static GHashTable *string_cache = NULL;

/* Keys that an older version or a hand-edited file lacks would otherwise read as 0, FALSE or "". */
static gboolean add_missing_defaults(void)
{
    g_autoptr(GKeyFile) defaults = g_key_file_new();
    g_key_file_load_from_data(defaults, default_config, strlen(default_config), G_KEY_FILE_NONE,
                              NULL);
    gboolean added = FALSE;
    g_auto(GStrv) groups = g_key_file_get_groups(defaults, NULL);
    for (int i = 0; groups[i]; i++) {
        g_auto(GStrv) keys = g_key_file_get_keys(defaults, groups[i], NULL, NULL);
        for (int j = 0; keys[j]; j++) {
            if (g_key_file_has_key(key_file, groups[i], keys[j], NULL)) continue;
            g_autofree gchar *value = g_key_file_get_value(defaults, groups[i], keys[j], NULL);
            g_key_file_set_value(key_file, groups[i], keys[j], value);
            added = TRUE;
        }
    }
    return added;
}

void config_init(void)
{
    g_free(conf_filepath);
    g_clear_pointer(&key_file, g_key_file_free);
    if (string_cache)
        g_hash_table_remove_all(string_cache);

    gchar *confdir = C_SILKTEX_CONFDIR;

    if (!g_file_test(confdir, G_FILE_TEST_IS_DIR)) {
        g_mkdir_with_parents(confdir, DIR_PERMS);
    }

    conf_filepath = g_build_filename(confdir, "silktex.ini", NULL);
    g_free(confdir);

    key_file = g_key_file_new();

    GError *error = NULL;
    if (!g_key_file_load_from_file(key_file, conf_filepath, G_KEY_FILE_NONE, &error)) {
        if (g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            slog(L_WARNING, "Config file not found, using defaults\n");
        } else {
            g_autofree gchar *backup = g_strconcat(conf_filepath, ".bak", NULL);
            gboolean kept = g_rename(conf_filepath, backup) == 0;
            slog(L_ERROR, "Config file unreadable (%s), resetting to defaults%s%s\n",
                 error->message, kept ? "; the old file is kept as " : "", kept ? backup : "");
        }
        g_clear_error(&error);

        g_key_file_load_from_data(key_file, default_config, strlen(default_config), G_KEY_FILE_NONE,
                                  NULL);
        config_save();
    }

    /* Migrate older config files that predate the Snippets section. */
    if (!g_key_file_has_group(key_file, "Snippets")) {
        g_key_file_set_string(key_file, "Snippets", "modifier1", "Shift");
        g_key_file_set_string(key_file, "Snippets", "modifier2", "Alt");
        config_save();
    }

    /* Migrate older configs that predate the Interface/theme key. */
    if (!g_key_file_has_key(key_file, "Interface", "theme", NULL)) {
        g_key_file_set_string(key_file, "Interface", "theme", "follow");
        config_save();
    }

    /* Old builds used "lightsout"; keep those configs readable. */
    if (g_key_file_has_key(key_file, "Interface", "theme", NULL)) {
        g_autofree char *theme = g_key_file_get_string(key_file, "Interface", "theme", NULL);
        if (g_strcmp0(theme, "lightsout") == 0) {
            g_key_file_set_string(key_file, "Interface", "theme", "dark");
            config_save();
        }
    }

    /* Editor colour scheme: prefer "auto" (follows Interface/theme). */
    if (g_key_file_has_key(key_file, "Editor", "style_scheme", NULL)) {
        g_autofree char *ss = g_key_file_get_string(key_file, "Editor", "style_scheme", NULL);
        if (ss && (g_strcmp0(ss, "Adwaita") == 0 || g_strcmp0(ss, "Adwaita-dark") == 0)) {
            g_key_file_set_string(key_file, "Editor", "style_scheme", "auto");
            config_save();
        }
    }

    if (!g_key_file_has_key(key_file, "Editor", "style_scheme_light", NULL)) {
        g_key_file_set_string(key_file, "Editor", "style_scheme_light", "silktex-gruvbox-light");
        config_save();
    }
    if (!g_key_file_has_key(key_file, "Editor", "style_scheme_dark", NULL)) {
        g_key_file_set_string(key_file, "Editor", "style_scheme_dark", "silktex-gruvbox-dark");
        config_save();
    }

    g_autofree char *config_version =
        g_key_file_get_string(key_file, "General", "config_version", NULL);
    gboolean legacy_config = g_strcmp0(config_version, C_PACKAGE_VERSION) != 0;
    gboolean legacy_synctex_default =
        config_version == NULL || g_str_has_prefix(config_version, "0.");

    /* SyncTeX should be enabled by default. Pre-1.0 configs may already
     * contain synctex=false from the previous default, so migrate those once. */
    if (!g_key_file_has_key(key_file, "Compile", "synctex", NULL) || legacy_synctex_default) {
        g_key_file_set_boolean(key_file, "Compile", "synctex", TRUE);
        config_save();
    }

    if (legacy_config) {
        g_key_file_set_string(key_file, "General", "config_version", C_PACKAGE_VERSION);
        config_save();
    }

    if (add_missing_defaults()) config_save();

    slog(L_INFO, "Configuration file: %s\n", conf_filepath);
}

void config_save(void)
{
    if (key_file == NULL || conf_filepath == NULL) return;

    GError *error = NULL;
    if (!g_key_file_save_to_file(key_file, conf_filepath, &error)) {
        slog(L_ERROR, "Failed to save config: %s\n", error->message);
        g_error_free(error);
    }
}

const gchar *config_get_string(const gchar *group, const gchar *key)
{
    if (key_file == NULL) return "";

    GError *error = NULL;
    gchar *value = g_key_file_get_string(key_file, group, key, &error);
    if (error != NULL) {
        g_clear_error(&error);
        return "";
    }

    if (!string_cache)
        string_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    gchar *cache_key = g_strdup_printf("%s\x01%s", group, key);
    g_hash_table_insert(string_cache, cache_key, value);
    return value;
}

gboolean config_get_boolean(const gchar *group, const gchar *key)
{
    if (key_file == NULL) return FALSE;

    GError *error = NULL;
    gboolean value = g_key_file_get_boolean(key_file, group, key, &error);

    if (error != NULL) {
        g_clear_error(&error);
        return FALSE;
    }
    return value;
}

gint config_get_integer(const gchar *group, const gchar *key)
{
    if (key_file == NULL) return 0;

    GError *error = NULL;
    gint value = g_key_file_get_integer(key_file, group, key, &error);

    if (error != NULL) {
        g_clear_error(&error);
        return 0;
    }
    return value;
}

void config_set_string(const gchar *group, const gchar *key, const gchar *value)
{
    if (key_file == NULL) return;
    g_key_file_set_string(key_file, group, key, value);
}

void config_set_boolean(const gchar *group, const gchar *key, gboolean value)
{
    if (key_file == NULL) return;
    g_key_file_set_boolean(key_file, group, key, value);
}

void config_set_integer(const gchar *group, const gchar *key, gint value)
{
    if (key_file == NULL) return;
    g_key_file_set_integer(key_file, group, key, value);
}
