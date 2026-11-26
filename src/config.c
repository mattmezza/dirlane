#include "dirlane.h"

#include <errno.h>
#include <string.h>

const char *const view_names[] = {"details", "icons", "compact"};
const char *const column_names[] = {"name", "size", "type", "modified", "created", "permissions", "owner"};
const char *const column_labels[] = {"Name", "Size", "Type", "Date modified", "Date created", "Permissions", "Owner"};
const char *const color_names[] = {"background", "sidebar", "surface", "foreground", "muted", "border", "accent", "selectionText", "error"};
const char *const color_defaults[] = {"#181214", "#1f191b", "#292124", "#fafafe", "#a8a7ac", "#40373b", "#f7b58a", "#181214", "#ff6546"};
const char *const action_names[] = {
    "back", "forward", "up", "home", "refresh", "terminal", "new-folder", "location",
    "search", "trash", "rename", "copy", "cut", "paste", "copy-path", "hidden",
    "details", "icons", "compact", "zoom-in", "zoom-out", "zoom-reset", "inspector",
    "preview", "select-all", "new-window", "undo", "thumbnails",
};
static const char *const action_defaults[] = {
    "Alt+Left", "Alt+Right", "Alt+Up", "Alt+Home", "F5", "Ctrl+Alt+t", "Ctrl+Shift+n",
    "Ctrl+l", "slash", "Delete;BackSpace", "Shift+Return", "Ctrl+c", "Ctrl+x", "Ctrl+v",
    "Ctrl+Shift+c", "Ctrl+h", "Ctrl+1", "Ctrl+2", "Ctrl+3",
    "Ctrl+plus;Ctrl+equal;Ctrl+KP_Add", "Ctrl+minus;Ctrl+KP_Subtract",
    "Ctrl+0", "F4", "space", "Ctrl+a", "Ctrl+n", "Ctrl+z", "Ctrl+t",
};

char *app_path(const char *env, const char *base, const char *file)
{
    const char *dir = g_getenv(env);
    if (dir && g_path_is_absolute(dir)) return g_build_filename(dir, "dirlane", file, NULL);
    return g_build_filename(g_get_home_dir(), base, "dirlane", file, NULL);
}

char *absolute(const char *value, const char *base)
{
    if (!value || !*value) return NULL;
    if (!strcmp(value, TRASH) || !strcmp(value, "trash:")) return g_strdup(TRASH);
    if (g_str_has_prefix(value, "file:")) {
        char *host = NULL;
        char *name = g_filename_from_uri(value, &host, NULL);
        if (host && g_ascii_strcasecmp(host, "localhost")) g_clear_pointer(&name, g_free);
        g_free(host);
        return name;
    }
    if (!strcmp(value, "$HOME") || !strcmp(value, "~")) return g_strdup(g_get_home_dir());
    if (g_str_has_prefix(value, "~/") || g_str_has_prefix(value, "$HOME/"))
        return g_canonicalize_filename(value + (value[0] == '~' ? 2 : 6), g_get_home_dir());
    return g_canonicalize_filename(value, base && g_path_is_absolute(base) ? base : NULL);
}

char *display_name(const char *path)
{
    return g_filename_display_name(path ? path : "");
}

char *format_size(const Settings *s, guint64 bytes)
{
    if (!g_ascii_strcasecmp(s->size_unit, "bytes"))
        return g_strdup_printf("%" G_GUINT64_FORMAT " B", bytes);
    static const char *const names[] = {"KB", "MB", "GB", "TB"};
    double scale = 1;
    for (size_t i = 0; i < ARRAY_SIZE(names); ++i) {
        scale *= 1000;
        if (!g_ascii_strcasecmp(s->size_unit, names[i]))
            return g_strdup_printf("%.2f %s", (double)bytes / scale, names[i]);
    }
    return g_format_size(bytes);
}

char *format_date(const Settings *s, gint64 value)
{
    if (!value) return g_strdup("—");
    GDateTime *time = g_date_time_new_from_unix_local(value);
    if (!time) return g_strdup("—");
    char *date = g_date_time_format(time, s->date_format);
    g_date_time_unref(time);
    return date ? date : g_strdup("—");
}

static int integer(GKeyFile *ini, const char *group, const char *key, int def, int min, int max)
{
    GError *error = NULL;
    int n = g_key_file_get_integer(ini, group, key, &error);
    if (error) {
        g_error_free(error);
        return def;
    }
    return CLAMP(n, min, max);
}

static gboolean boolean(GKeyFile *ini, const char *group, const char *key, gboolean def)
{
    GError *error = NULL;
    gboolean value = g_key_file_get_boolean(ini, group, key, &error);
    if (error) {
        g_error_free(error);
        return def;
    }
    return value;
}

static char *string(GKeyFile *ini, const char *group, const char *key, const char *def)
{
    char *s = g_key_file_get_string(ini, group, key, NULL);
    return s ? s : g_strdup(def);
}

static int option(const char *value, const char *const *options, int count, int def)
{
    for (int i = 0; i < count; ++i)
        if (value && !g_ascii_strcasecmp(value, options[i])) return i;
    return def;
}

void settings_init(Settings *s, const char *override)
{
    GKeyFile *f = g_key_file_new();
    char *path = override ? g_strdup(override) : app_path("XDG_CONFIG_HOME", ".config", "config.ini");
    GError *error = NULL;
    if (!g_key_file_load_from_file(f, path, G_KEY_FILE_NONE, &error) &&
        !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
        g_printerr("dirlane: %s\n", error->message);
    g_clear_error(&error);
    g_free(path);
    s->ini = f;
    s->font = string(f, "theme", "font", "Geist");
    s->mono = string(f, "theme", "mono-font", "Geist Mono");
    s->font_size = integer(f, "theme", "font-size", 14, 9, 32);
    s->mono_size = integer(f, "theme", "mono-size", 12, 9, 30);
    s->radius = integer(f, "theme", "corner-radius", 6, 0, 30);
    s->animate = boolean(f, "theme", "animate", TRUE);
    for (int i = 0; i < COLOR_COUNT; ++i)
        s->colors[i] = string(f, "theme", color_names[i], color_defaults[i]);
    for (int i = 0; i < ACT_COUNT; ++i)
        s->keys[i] = string(f, "keys", action_names[i], action_defaults[i]);

    s->terminal = string(f, "commands", "terminal", "$TERMINAL");
    s->preview = string(f, "commands", "preview", "view open");
    char *home = string(f, "navigation", "home", "$HOME");
    char *root = string(f, "navigation", "tree-root", "$HOME");
    s->home = absolute(home, NULL);
    s->root = absolute(root, NULL);
    g_free(home);
    g_free(root);
    if (!s->home) s->home = g_strdup(g_get_home_dir());
    if (!s->root) s->root = g_strdup(g_get_home_dir());
    s->date_format = string(f, "listing", "date-format", "%Y-%m-%d %H:%M");
    s->size_unit = string(f, "listing", "size-unit", "human");
    s->width = integer(f, "window", "width", 1120, 490, 8192);
    s->height = integer(f, "window", "height", 720, 340, 8192);
    s->sidebar_width = integer(f, "window", "sidebar-width", 224, 120, 540);
    s->inspector_width = integer(f, "window", "inspector-width", 266, 150, 600);
    s->zoom = integer(f, "listing", "zoom", 100, 60, 200);
    s->thumbnail_limit = integer(f, "listing", "thumbnail-limit-mib", 32, 1, 256);
    s->double_click = integer(f, "navigation", "double-click-ms", 350, 100, 1000);
    char *view = string(f, "listing", "mode", "details");
    char *sort = string(f, "listing", "sort", "name");
    char *conflict = string(f, "operations", "on-conflict", "ask");
    s->view = option(view, view_names, VIEW_COUNT, DETAILS);
    s->sort = option(sort, column_names, COLUMN_COUNT, NAME);
    s->ask_conflicts = !strcmp(conflict, "ask");
    s->conflict = !strcmp(conflict, "keep-both") ? KEEP_BOTH :
                  !strcmp(conflict, "replace") ? REPLACE : SKIP;
    g_free(view);
    g_free(sort);
    g_free(conflict);

    static const int widths[] = {265, 91, 125, 138, 155, 110, 120};
    for (int i = 0; i < COLUMN_COUNT; ++i)
        s->widths[i] = integer(f, "column-widths", column_names[i], widths[i], 48, 2000);
    char *columns = string(f, "listing", "columns", "name,size,type,modified");
    char **parts = g_strsplit(columns, ",", -1);
    gboolean seen[COLUMN_COUNT] = {0};
    for (char **p = parts; *p; ++p) {
        int col = option(g_strstrip(*p), column_names, COLUMN_COUNT, -1);
        if (col >= 0 && !seen[col]) {
            seen[col] = TRUE;
            s->columns[s->column_count++] = col;
        }
    }
    if (!s->column_count) s->columns[s->column_count++] = NAME;
    g_strfreev(parts);
    g_free(columns);
    s->descending = boolean(f, "listing", "descending", FALSE);
    s->dirs_first = boolean(f, "listing", "directories-first", TRUE);
    s->hidden = boolean(f, "listing", "show-hidden", FALSE);
    s->thumbnails = boolean(f, "listing", "thumbnails", TRUE);
    s->inspector = boolean(f, "window", "inspector", FALSE);
    s->show_sidebar = boolean(f, "window", "sidebar", TRUE);
    s->remember_layout = boolean(f, "window", "remember-layout", TRUE);
    s->remember_favorites = boolean(f, "navigation", "remember-favorites", TRUE);
    s->show_mounts = boolean(f, "navigation", "show-mounts", TRUE);
    s->home_button = boolean(f, "toolbar", "home", TRUE);
    s->up_button = boolean(f, "toolbar", "parent", TRUE);
    s->history_buttons = boolean(f, "toolbar", "history", TRUE);
    s->terminal_button = boolean(f, "toolbar", "terminal", TRUE);
    s->new_button = boolean(f, "toolbar", "new-folder", FALSE);
}

void settings_clear(Settings *s)
{
    g_free(s->font);
    g_free(s->mono);
    g_free(s->terminal);
    g_free(s->preview);
    g_free(s->home);
    g_free(s->root);
    g_free(s->date_format);
    g_free(s->size_unit);
    for (int i = 0; i < COLOR_COUNT; ++i) g_free(s->colors[i]);
    for (int i = 0; i < ACT_COUNT; ++i) g_free(s->keys[i]);
    g_key_file_unref(s->ini);
}

void state_read(App *a)
{
    Settings *s = &a->config;
    a->state_path = app_path("XDG_STATE_HOME", ".local/state", "state.ini");
    GKeyFile *state = g_key_file_new();
    g_key_file_load_from_file(state, a->state_path, G_KEY_FILE_NONE, NULL);
    a->view = s->view;
    a->sort = s->sort;
    a->descending = s->descending;
    a->hidden = s->hidden;
    a->thumbs = s->thumbnails;
    a->inspector = s->inspector;
    a->sidebar = s->show_sidebar;
    a->zoom = s->zoom;
    memcpy(a->column_widths, s->widths, sizeof a->column_widths);
    if (s->remember_layout && a->pick.mode == BROWSE) {
        a->view = integer(state, "layout", "mode", a->view, 0, VIEW_COUNT - 1);
        a->sort = integer(state, "layout", "sort", a->sort, 0, COLUMN_COUNT - 1);
        a->descending = boolean(state, "layout", "descending", a->descending);
        a->hidden = boolean(state, "layout", "hidden", a->hidden);
        a->thumbs = boolean(state, "layout", "thumbnails", a->thumbs);
        a->inspector = boolean(state, "layout", "inspector", a->inspector);
        a->sidebar = boolean(state, "layout", "sidebar", a->sidebar);
        a->zoom = integer(state, "layout", "zoom", a->zoom, 60, 200);
        for (int i = 0; i < COLUMN_COUNT; ++i)
            a->column_widths[i] = integer(state, "widths", column_names[i], a->column_widths[i], 48, 2000);
    }

    if (s->remember_favorites && g_key_file_has_key(state, "favorites", "paths", NULL)) {
        gsize n = 0, labels_n = 0;
        char **paths = g_key_file_get_string_list(state, "favorites", "paths", &n, NULL);
        char **labels = g_key_file_get_string_list(state, "favorites", "labels", &labels_n, NULL);
        for (gsize i = 0; paths && i < n; ++i) model_favorite(a, paths[i], i < labels_n ? labels[i] : NULL);
        g_strfreev(paths);
        g_strfreev(labels);
    } else {
        gsize n = 0;
        char **labels = g_key_file_get_keys(s->ini, "favorites", &n, NULL);
        if (!labels) {
            model_favorite(a, s->home, "Home");
            model_favorite(a, TRASH, "Trash");
        }
        for (gsize i = 0; labels && i < n; ++i) {
            char *path = g_key_file_get_string(s->ini, "favorites", labels[i], NULL);
            model_favorite(a, path, labels[i]);
            g_free(path);
        }
        g_strfreev(labels);
    }
    g_key_file_unref(state);
}

static void write_state(App *a, gboolean favorites)
{
    if (!a->state_path || (favorites ? !a->config.remember_favorites :
                           a->pick.mode != BROWSE || !a->config.remember_layout)) return;
    GKeyFile *state = g_key_file_new();
    g_key_file_load_from_file(state, a->state_path, G_KEY_FILE_NONE, NULL);
    if (!favorites) {
        g_key_file_set_integer(state, "layout", "mode", a->view);
        g_key_file_set_integer(state, "layout", "sort", a->sort);
        g_key_file_set_boolean(state, "layout", "descending", a->descending);
        g_key_file_set_boolean(state, "layout", "hidden", a->hidden);
        g_key_file_set_boolean(state, "layout", "thumbnails", a->thumbs);
        g_key_file_set_boolean(state, "layout", "inspector", a->inspector);
        g_key_file_set_boolean(state, "layout", "sidebar", a->sidebar);
        g_key_file_set_integer(state, "layout", "zoom", a->zoom);
        for (int i = 0; i < COLUMN_COUNT; ++i)
            g_key_file_set_integer(state, "widths", column_names[i], a->column_widths[i]);
    } else {
        char **paths = g_new0(char *, a->favorites->len + 1);
        const char **labels = g_new0(const char *, a->favorites->len + 1);
        for (guint i = 0; i < a->favorites->len; ++i) {
            Place *p = g_ptr_array_index(a->favorites, i);
            paths[i] = !strcmp(p->path, TRASH) ? g_strdup(TRASH) : g_filename_to_uri(p->path, NULL, NULL);
            labels[i] = p->label;
        }
        g_key_file_set_string_list(state, "favorites", "paths", (const char *const *)paths, a->favorites->len);
        g_key_file_set_string_list(state, "favorites", "labels", labels, a->favorites->len);
        g_strfreev(paths);
        g_free(labels);
    }
    char *dir = g_path_get_dirname(a->state_path);
    GError *error = NULL;
    if (g_mkdir_with_parents(dir, 0700)) model_notice(a, "Could not save state: %s", g_strerror(errno));
    else if (!g_key_file_save_to_file(state, a->state_path, &error)) {
        model_notice(a, "%s", error->message);
        g_error_free(error);
    }
    g_free(dir);
    g_key_file_unref(state);
}

void state_write(App *a) { write_state(a, FALSE); }
void state_favorites(App *a) { write_state(a, TRUE); }
