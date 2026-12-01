#include "dirlane.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

const char *const view_names[] = {"details", "icons", "compact", "sequence", "tree"};
const char *const column_names[] = {"name", "size", "type", "modified", "created", "permissions", "owner"};
const char *const column_labels[] = {"Name", "Size", "Type", "Date modified", "Date created", "Permissions", "Owner"};
const char *const color_names[] = {"background", "sidebar", "surface", "foreground", "muted", "border", "accent", "selectionText", "error"};
const char *const color_defaults[] = {"#181214", "#1f191b", "#292124", "#fafafe", "#a8a7ac", "#40373b", "#f7b58a", "#181214", "#ff6546"};
const char *const action_names[] = {
    "back", "forward", "up", "home", "refresh", "terminal", "new-folder", "location",
    "search", "trash", "rename", "copy", "cut", "paste", "copy-path", "hidden", "parent-folder",
    "details", "icons", "compact", "sequence", "tree", "zoom-in", "zoom-out", "zoom-reset", "inspector",
    "preview", "select-all", "new-window", "undo", "thumbnails", "close-window",
};
static const char *const action_defaults[] = {
    "Alt+Left", "Alt+Right", "Alt+Up", "Alt+Home", "F5", "Ctrl+Alt+t", "Ctrl+Shift+n",
    "Ctrl+l", "slash", "Delete;BackSpace", "Shift+Return", "Ctrl+c", "Ctrl+x", "Ctrl+v",
    "Ctrl+Shift+c", "Ctrl+h", "Ctrl+Shift+h", "Ctrl+1", "Ctrl+2", "Ctrl+3", "Ctrl+4", "Ctrl+5",
    "Ctrl+plus;Ctrl+equal;Ctrl+KP_Add", "Ctrl+minus;Ctrl+KP_Subtract",
    "Ctrl+0", "F4", "space", "Ctrl+a", "Ctrl+n", "Ctrl+z", "Ctrl+t", "Ctrl+w",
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
    s->drag_hover_ms = integer(f, "navigation", "drag-hover-ms", 1500, 0, 60000);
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
    s->show_parent = boolean(f, "listing", "show-parent", FALSE);
    s->thumbnails = boolean(f, "listing", "thumbnails", TRUE);
    s->inspector = boolean(f, "window", "inspector", FALSE);
    s->auto_inspector = boolean(f, "window", "auto-inspector", TRUE);
    s->show_sidebar = boolean(f, "window", "sidebar", TRUE);
    s->remember_layout = boolean(f, "window", "remember-layout", TRUE);
    s->remember_favorites = boolean(f, "navigation", "remember-favorites", TRUE);
    s->show_mounts = boolean(f, "navigation", "show-mounts", TRUE);
    s->home_button = boolean(f, "toolbar", "home", FALSE);
    s->refresh_button = boolean(f, "toolbar", "refresh", FALSE);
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

static GKeyFile *state_file(const App *a)
{
    GKeyFile *state = g_key_file_new();
    g_key_file_load_from_file(state, a->state_path, G_KEY_FILE_NONE, NULL);
    return state;
}

static char *folder_group(const char *path)
{
    if (!path) return NULL;
    char *uri = !strcmp(path, TRASH) ? g_strdup(TRASH) : g_filename_to_uri(path, NULL, NULL);
    if (!uri) return NULL;
    char *group = g_strconcat("folder ", uri, NULL);
    g_free(uri);
    return group;
}

static void read_folder(App *a, GKeyFile *state, const char *group)
{
    const Settings *s = &a->config;
    a->view = s->view;
    a->sort = s->sort;
    a->descending = s->descending;
    a->hidden = s->hidden;
    a->show_parent = s->show_parent;
    a->thumbs = s->thumbnails;
    a->zoom = s->zoom;
    memcpy(a->column_widths, s->widths, sizeof a->column_widths);
    if (!group) return;
    a->view = integer(state, group, "mode", a->view, 0, VIEW_COUNT - 1);
    a->sort = integer(state, group, "sort", a->sort, 0, COLUMN_COUNT - 1);
    a->descending = boolean(state, group, "descending", a->descending);
    a->hidden = boolean(state, group, "hidden", a->hidden);
    a->show_parent = boolean(state, group, "show-parent", a->show_parent);
    a->thumbs = boolean(state, group, "thumbnails", a->thumbs);
    a->zoom = integer(state, group, "zoom", a->zoom, 60, 200);
    for (int i = 0; i < COLUMN_COUNT; ++i)
        a->column_widths[i] = integer(state, group, column_names[i], a->column_widths[i], 48, 2000);
}

void state_folder(App *a)
{
    char *group = a->config.remember_layout && a->pick.mode == BROWSE ? folder_group(a->location) : NULL;
    GKeyFile *state = group ? state_file(a) : NULL;
    read_folder(a, state, group);
    g_clear_pointer(&state, g_key_file_unref);
    g_free(group);
}

static void read_favorites(App *a, GKeyFile *state)
{
    g_ptr_array_set_size(a->favorites, 0);
    if (a->config.remember_favorites && g_key_file_has_key(state, "favorites", "paths", NULL)) {
        gsize n = 0, labels_n = 0;
        char **paths = g_key_file_get_string_list(state, "favorites", "paths", &n, NULL);
        char **labels = g_key_file_get_string_list(state, "favorites", "labels", &labels_n, NULL);
        for (gsize i = 0; paths && i < n; ++i) model_favorite(a, paths[i], i < labels_n ? labels[i] : NULL);
        g_strfreev(paths);
        g_strfreev(labels);
    } else {
        gsize n = 0;
        GKeyFile *ini = a->config.ini;
        char **labels = g_key_file_get_keys(ini, "favorites", &n, NULL);
        if (!labels) model_favorite(a, a->config.home, "Home");
        for (gsize i = 0; labels && i < n; ++i) {
            char *path = g_key_file_get_string(ini, "favorites", labels[i], NULL);
            model_favorite(a, path, labels[i]);
            g_free(path);
        }
        g_strfreev(labels);
    }
    model_favorite(a, TRASH, NULL);
    a->dirty = TRUE;
}

static void state_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                          GFileMonitorEvent event, gpointer data)
{
    (void)monitor; (void)event;
    App *a = data;
    GFile *state = g_file_new_for_path(a->state_path);
    gboolean changed = (file && g_file_equal(file, state)) || (other && g_file_equal(other, state));
    g_object_unref(state);
    if (!changed || a->quitting) return;
    GKeyFile *stored = state_file(a);
    read_favorites(a, stored);
    g_key_file_unref(stored);
}

void state_read(App *a)
{
    const Settings *s = &a->config;
    a->state_path = app_path("XDG_STATE_HOME", ".local/state", "state.ini");
    GKeyFile *state = state_file(a);
    read_folder(a, NULL, NULL);
    a->inspector = s->inspector;
    a->auto_inspector = s->auto_inspector && a->pick.mode == BROWSE;
    a->inspector_override = -1;
    a->sidebar = s->show_sidebar;
    a->sidebar_width = s->sidebar_width;
    a->inspector_width = s->inspector_width;
    if (s->remember_layout && a->pick.mode == BROWSE) {
        a->inspector = boolean(state, "layout", "inspector", a->inspector);
        a->auto_inspector = boolean(state, "layout", "auto-inspector", a->auto_inspector);
        a->sidebar = boolean(state, "layout", "sidebar", a->sidebar);
        a->sidebar_width = integer(state, "layout", "sidebar-width", a->sidebar_width, 120, 540);
        a->inspector_width = integer(state, "layout", "inspector-width", a->inspector_width, 150, 600);
    }
    read_favorites(a, state);
    g_key_file_unref(state);
    if (s->remember_favorites) {
        char *dir = g_path_get_dirname(a->state_path);
        if (!g_mkdir_with_parents(dir, 0700)) {
            GFile *file = g_file_new_for_path(dir);
            a->state_monitor = g_file_monitor_directory(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
            if (a->state_monitor)
                g_signal_connect(a->state_monitor, "changed", G_CALLBACK(state_changed), a);
            g_object_unref(file);
        }
        g_free(dir);
    }
}

static int lock_state(App *a)
{
    char *dir = g_path_get_dirname(a->state_path);
    char *path = g_build_filename(dir, "state.lock", NULL);
    int fd = -1, result;
    if (g_mkdir_with_parents(dir, 0700) == 0)
        fd = g_open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        do result = flock(fd, LOCK_EX); while (result < 0 && errno == EINTR);
        if (result < 0) {
            int error = errno;
            close(fd);
            errno = error;
            fd = -1;
        }
    }
    if (fd < 0) model_notice(a, "Could not lock state: %s", g_strerror(errno));
    g_free(path);
    g_free(dir);
    return fd;
}

static void save_state(App *a, GKeyFile *state, int fd)
{
    GError *error = NULL;
    if (!g_key_file_save_to_file(state, a->state_path, &error)) {
        model_notice(a, "%s", error->message);
        g_error_free(error);
    }
    g_key_file_unref(state);
    close(fd);
}

static char *sequence_width_group(App *a, const char *path)
{
    return a->pick.mode == BROWSE && a->config.remember_layout ? folder_group(path) : NULL;
}

int state_sequence_width(App *a, const char *path)
{
    g_autofree char *group = sequence_width_group(a, path);
    if (!group) return 0;
    g_autoptr(GKeyFile) state = state_file(a);
    return integer(state, group, "sequence-width", 0, SEQUENCE_MIN_WIDTH, SEQUENCE_MAX_WIDTH);
}

void state_save_sequence_width(App *a, const char *path, int width)
{
    g_autofree char *group = sequence_width_group(a, path);
    if (!group) return;
    int fd = lock_state(a);
    if (fd < 0) return;
    GKeyFile *state = state_file(a);
    g_key_file_set_integer(state, group, "sequence-width", width);
    save_state(a, state, fd);
}

void state_write(App *a, StateChange change, Column column)
{
    if (a->pick.mode != BROWSE || !a->config.remember_layout) return;
    char *folder = change <= SAVE_WIDTH ? folder_group(a->location) : NULL;
    if (change <= SAVE_WIDTH && !folder) return;
    int fd = lock_state(a);
    if (fd < 0) {
        g_free(folder);
        return;
    }
    GKeyFile *state = state_file(a);
    const char *layout = "layout";
    switch (change) {
    case SAVE_VIEW: g_key_file_set_integer(state, folder, "mode", a->view); break;
    case SAVE_SORT:
        g_key_file_set_integer(state, folder, "sort", a->sort);
        g_key_file_set_boolean(state, folder, "descending", a->descending);
        break;
    case SAVE_HIDDEN: g_key_file_set_boolean(state, folder, "hidden", a->hidden); break;
    case SAVE_PARENT: g_key_file_set_boolean(state, folder, "show-parent", a->show_parent); break;
    case SAVE_THUMBS: g_key_file_set_boolean(state, folder, "thumbnails", a->thumbs); break;
    case SAVE_ZOOM: g_key_file_set_integer(state, folder, "zoom", a->zoom); break;
    case SAVE_WIDTH: g_key_file_set_integer(state, folder, column_names[column], a->column_widths[column]); break;
    case SAVE_SIDEBAR: g_key_file_set_boolean(state, layout, "sidebar", a->sidebar); break;
    case SAVE_SIDEBAR_WIDTH: g_key_file_set_integer(state, layout, "sidebar-width", a->sidebar_width); break;
    case SAVE_INSPECTOR_WIDTH: g_key_file_set_integer(state, layout, "inspector-width", a->inspector_width); break;
    case SAVE_INSPECTOR: g_key_file_set_boolean(state, layout, "inspector", a->inspector); break;
    case SAVE_AUTO_INSPECTOR:
        g_key_file_set_boolean(state, layout, "auto-inspector", a->auto_inspector);
        g_key_file_set_boolean(state, layout, "inspector", a->inspector);
        break;
    }
    save_state(a, state, fd);
    g_free(folder);
}

static int favorite_index(App *a, const char *path)
{
    for (guint i = 0; i < a->favorites->len; ++i)
        if (!strcmp(((Place *)a->favorites->pdata[i])->path, path)) return i;
    return -1;
}

static gboolean change_favorite(App *a, const char *input, const char *label, gboolean remove,
                                const char *relative_to, gboolean after)
{
    g_autofree char *path = absolute(input, a->location);
    if (!path) return TRUE;
    if (remove && !strcmp(path, TRASH)) return FALSE;
    g_autofree char *target = g_strdup(relative_to);
    g_autofree char *name = g_strdup(label);
    int fd = a->config.remember_favorites ? lock_state(a) : -1;
    GKeyFile *state = fd >= 0 ? state_file(a) : NULL;
    if (state) read_favorites(a, state);
    if (remove) {
        int from = favorite_index(a, path);
        if (from >= 0) g_ptr_array_remove_index(a->favorites, from);
    } else if (target) {
        int from = favorite_index(a, path), to = favorite_index(a, target);
        if (from >= 0 && to >= 0 && from != to) {
            Place *favorite = g_ptr_array_steal_index(a->favorites, from);
            g_ptr_array_insert(a->favorites, to - (from < to) + after, favorite);
        }
    } else model_favorite(a, path, name);
    if (state) {
        const guint len = a->favorites->len;
        char **paths = g_new0(char *, len + 1);
        const char **labels = g_new0(const char *, len + 1);
        for (guint i = 0; i < len; ++i) {
            Place *p = a->favorites->pdata[i];
            paths[i] = !strcmp(p->path, TRASH) ? g_strdup(TRASH) : g_filename_to_uri(p->path, NULL, NULL);
            labels[i] = p->label;
        }
        g_key_file_set_string_list(state, "favorites", "paths", (const char *const *)paths, len);
        g_key_file_set_string_list(state, "favorites", "labels", labels, len);
        g_strfreev(paths);
        g_free(labels);
        save_state(a, state, fd);
    }
    a->dirty = TRUE;
    return TRUE;
}

void state_favorite(App *a, const char *path, const char *label)
{
    change_favorite(a, path, label, FALSE, NULL, FALSE);
}

gboolean state_remove_favorite(App *a, const char *path)
{
    return change_favorite(a, path, NULL, TRUE, NULL, FALSE);
}

void state_reorder_favorite(App *a, const char *path, const char *target, gboolean after)
{
    change_favorite(a, path, NULL, FALSE, target, after);
}
