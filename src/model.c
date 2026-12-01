#include "dirlane.h"

#include <errno.h>
#include <gio/gunixmounts.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define ATTRS "standard::name,standard::display-name,standard::type,standard::size," \
              "standard::is-symlink,standard::symlink-target,unix::mode,unix::device,unix::inode," \
              "owner::user,time::modified,time::created"

typedef struct {
    char *path;
    GPtrArray *entries, *watch_dirs;
    guint64 free_bytes;
    gboolean free_known, push;
    guint serial;
    int history;
} Scan;

typedef struct {
    App *app;
    char *path;
    GPtrArray *entries;
    GFileMonitor *monitor;
    GCancellable *cancel;
    unsigned serial, refresh_source;
    gboolean failed;
} ListingFolder;

typedef struct {
    char *path;
    unsigned serial;
} ListingScan;

static void entry_free(gpointer data)
{
    Entry *e = data;
    g_free(e->path); g_free(e->name); g_free(e->label); g_free(e->folded); g_free(e->collation);
    g_free(e->content_type); g_free(e->type); g_free(e->owner); g_free(e->link);
    g_free(e->original); g_free(e->trash_info); g_free(e->deleted);
    g_free(e);
}

static void place_free(gpointer data)
{
    Place *p = data;
    g_free(p->path); g_free(p->label); g_free(p->device); g_free(p);
}

static void add_place(GPtrArray *list, const char *path, const char *name, int depth,
                      gboolean expanded, gboolean fixed, gboolean mount, const char *device)
{
    Place *p = g_new0(Place, 1);
    p->path = g_strdup(path);
    p->label = g_strdup(name);
    p->device = g_strdup(device);
    p->depth = depth;
    p->expanded = expanded;
    p->fixed = fixed;
    p->mount = mount;
    p->can_mount = !!device;
    g_ptr_array_add(list, p);
}

void model_notice(App *a, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    g_free(a->notice);
    a->notice = fmt ? g_strdup_vprintf(fmt, args) : NULL;
    a->notice_until = fmt ? g_get_monotonic_time() + 5500000 : 0;
    va_end(args);
    a->dirty = TRUE;
}

static GPtrArray *enumerate(const char *path, GCancellable *cancel, GError **error)
{
    GFile *file = g_file_new_for_path(path);
    GFileEnumerator *items = g_file_enumerate_children(file, ATTRS, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                     cancel, error);
    g_object_unref(file);
    if (!items) return NULL;
    GPtrArray *entries = g_ptr_array_new_with_free_func(entry_free);
    GHashTable *descriptions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GFileInfo *info;
    while ((info = g_file_enumerator_next_file(items, cancel, error))) {
        Entry *e = g_new0(Entry, 1);
        e->name = g_strdup(g_file_info_get_name(info));
        e->path = g_build_filename(path, e->name, NULL);
        e->label = g_strdup(g_file_info_get_display_name(info));
        if (!e->label) e->label = display_name(e->name);
        e->folded = g_utf8_casefold(e->label, -1);
        e->collation = g_utf8_collate_key_for_filename(e->folded, -1);
        e->hidden = e->name[0] == '.';
        e->size = g_file_info_get_size(info);
        e->device = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_DEVICE);
        e->inode = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_UNIX_INODE);
        e->modified = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
        e->created = g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_CREATED);
        e->mode = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE);
        e->owner = g_strdup(g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_OWNER_USER));
        e->symlink = g_file_info_get_is_symlink(info);
        e->link = e->symlink ? g_strdup(g_file_info_get_symlink_target(info)) : NULL;
        e->directory = g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY ||
                       (e->symlink && g_file_test(e->path, G_FILE_TEST_IS_DIR));
        e->content_type = e->directory ? g_strdup("inode/directory") :
                                       g_content_type_guess(e->name, NULL, 0, NULL);
        const char *description = g_hash_table_lookup(descriptions, e->content_type);
        if (!description) {
            char *type = g_content_type_get_description(e->content_type);
            description = type ? type : g_strdup("File");
            g_hash_table_insert(descriptions, g_strdup(e->content_type), (gpointer)description);
        }
        e->type = g_strdup(description);
        g_ptr_array_add(entries, e);
        g_object_unref(info);
    }
    g_object_unref(items);
    g_hash_table_unref(descriptions);
    if (error && *error) {
        g_ptr_array_unref(entries);
        return NULL;
    }
    return entries;
}

static gboolean valid_trash_dir(const char *path)
{
    struct stat st;
    return g_lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid();
}

static void collect_trash(Scan *scan, const char *base, const char *top, GCancellable *cancel)
{
    if (!valid_trash_dir(base)) return;
    char *files = g_build_filename(base, "files", NULL);
    char *infos = g_build_filename(base, "info", NULL);
    if (!valid_trash_dir(files) || !valid_trash_dir(infos)) goto done;
    g_ptr_array_add(scan->watch_dirs, g_strdup(files));
    GPtrArray *entries = enumerate(files, cancel, NULL);
    if (!entries) goto done;
    for (guint i = 0; i < entries->len; ++i) {
        Entry *e = g_ptr_array_index(entries, i);
        char *info_name = g_strconcat(e->name, ".trashinfo", NULL);
        char *info_path = g_build_filename(infos, info_name, NULL);
        g_free(info_name);
        struct stat st;
        GKeyFile *record = g_key_file_new();
        if (g_lstat(info_path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size < 65536 &&
            g_key_file_load_from_file(record, info_path, G_KEY_FILE_NONE, NULL)) {
            char *escaped = g_key_file_get_string(record, "Trash Info", "Path", NULL);
            char *path = escaped ? g_uri_unescape_string(escaped, NULL) : NULL;
            if (path && *path) {
                if (!top && g_path_is_absolute(path)) {
                    e->original = g_strdup(path);
                } else if (top && !g_path_is_absolute(path)) {
                    char **parts = g_strsplit(path, "/", -1);
                    if (!g_strv_contains((const char *const *)parts, ".."))
                        e->original = g_canonicalize_filename(path, top);
                    g_strfreev(parts);
                }
            }
            if (e->original) {
                char *basename = g_path_get_basename(e->original);
                g_free(e->label);
                g_free(e->folded); g_free(e->collation);
                e->label = display_name(basename);
                e->folded = g_utf8_casefold(e->label, -1);
                e->collation = g_utf8_collate_key_for_filename(e->folded, -1);
                e->deleted = g_key_file_get_string(record, "Trash Info", "DeletionDate", NULL);
                g_free(basename);
            }
            g_free(path);
            g_free(escaped);
        }
        g_key_file_unref(record);
        e->trash_info = info_path;
    }
    while (entries->len) g_ptr_array_add(scan->entries, g_ptr_array_steal_index_fast(entries, entries->len - 1));
    g_ptr_array_unref(entries);
done:
    g_free(infos);
    g_free(files);
}

static void scan_trash(Scan *scan, GCancellable *cancel)
{
    scan->entries = g_ptr_array_new_with_free_func(entry_free);
    const char *data = g_get_user_data_dir();
    char *home = g_build_filename(data, "Trash", NULL);
    collect_trash(scan, home, NULL, cancel);
    if (!scan->watch_dirs->len) {
        const char *watch = g_file_test(home, G_FILE_TEST_IS_DIR) ? home : data;
        if (g_file_test(watch, G_FILE_TEST_IS_DIR)) g_ptr_array_add(scan->watch_dirs, g_strdup(watch));
    }
    g_free(home);
    GList *mounts = g_unix_mount_entries_get(NULL);
    char *uid = g_strdup_printf("%u", (unsigned)getuid());
    char *name = g_strconcat(".Trash-", uid, NULL);
    for (GList *p = mounts; p && !g_cancellable_is_cancelled(cancel); p = p->next) {
        GUnixMountEntry *mount = p->data;
        const char *top = g_unix_mount_entry_get_mount_path(mount);
        if (g_unix_mount_entry_is_system_internal(mount) && strcmp(top, "/")) continue;
        char *shared = g_build_filename(top, ".Trash", NULL);
        struct stat st;
        if (g_lstat(shared, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX)) {
            char *path = g_build_filename(shared, uid, NULL);
            collect_trash(scan, path, top, cancel);
            g_free(path);
        }
        g_free(shared);
        char *path = g_build_filename(top, name, NULL);
        collect_trash(scan, path, top, cancel);
        g_free(path);
    }
    g_free(name); g_free(uid);
    g_list_free_full(mounts, (GDestroyNotify)g_unix_mount_entry_free);
}

GPtrArray *model_trashed(GCancellable *cancel)
{
    Scan scan = {.watch_dirs = g_ptr_array_new_with_free_func(g_free)};
    scan_trash(&scan, cancel);
    g_ptr_array_unref(scan.watch_dirs);
    return scan.entries;
}

static void scan_free(gpointer data)
{
    Scan *scan = data;
    g_free(scan->path);
    g_clear_pointer(&scan->entries, g_ptr_array_unref);
    g_ptr_array_unref(scan->watch_dirs);
    g_free(scan);
}

static void scan_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    Scan *scan = data;
    GError *error = NULL;
    const char *disk = scan->path;
    if (!strcmp(scan->path, TRASH)) {
        scan_trash(scan, cancel);
        disk = g_get_user_data_dir();
    } else {
        scan->entries = enumerate(scan->path, cancel, &error);
        g_ptr_array_add(scan->watch_dirs, g_strdup(scan->path));
    }
    if (error) {
        g_task_return_error(task, error);
        return;
    }
    struct statvfs space;
    if (statvfs(disk, &space) == 0 ||
        (!strcmp(scan->path, TRASH) && statvfs(g_get_home_dir(), &space) == 0)) {
        scan->free_known = TRUE;
        scan->free_bytes = (guint64)space.f_bavail * space.f_frsize;
    }
    g_task_return_boolean(task, TRUE);
}

static gboolean refresh_delay(gpointer data)
{
    App *a = data;
    a->refresh_source = 0;
    if (!a->busy && !a->quitting) model_refresh(a);
    return G_SOURCE_REMOVE;
}

static void changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data)
{
    (void)monitor; (void)file; (void)other; (void)event;
    App *a = data;
    if (a->refresh_source) g_source_remove(a->refresh_source);
    a->refresh_source = g_timeout_add(100, refresh_delay, a);
}

static void scan_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    App *a = data;
    GTask *task = G_TASK(result);
    Scan *scan = g_task_get_task_data(task);
    GError *error = NULL;
    gboolean ok = g_task_propagate_boolean(task, &error);
    --a->scans;
    if (a->quitting || a->load_serial != scan->serial) goto out;
    a->busy = FALSE;
    g_clear_pointer(&a->pending_location, g_free);
    if (!ok) {
        model_notice(a, "%s", error->message);
        if (!a->location && strcmp(scan->path, a->config.home)) model_load(a, a->config.home, TRUE);
        else if (!a->location && strcmp(scan->path, "/")) model_load(a, "/", TRUE);
        goto out;
    }
    gboolean changed_location = !a->location || strcmp(a->location, scan->path);
    if (changed_location) {
        model_listing_reset(a);
        model_clear_selection(a);
        g_clear_pointer(&a->query, g_free);
        if (a->location) model_notice(a, NULL);
        if (a->field == SEARCH) a->field = NORMAL;
        a->data_scroll = 0;
    }
    if (scan->push && (changed_location || !a->history->len)) {
        g_ptr_array_set_size(a->history, a->history_at + 1);
        g_ptr_array_add(a->history, g_strdup(scan->path));
        a->history_at = a->history->len - 1;
    } else if (scan->history >= 0) {
        a->history_at = scan->history;
    }
    g_free(a->location);
    a->location = g_strdup(scan->path);
    if (changed_location) state_folder(a);
    g_ptr_array_unref(a->entries);
    a->entries = g_steal_pointer(&scan->entries);
    g_ptr_array_set_size(a->monitors, 0);
    for (guint i = 0; i < scan->watch_dirs->len; ++i) {
        GFile *dir = g_file_new_for_path(g_ptr_array_index(scan->watch_dirs, i));
        GFileMonitor *monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
        g_object_unref(dir);
        if (monitor) {
            g_signal_connect(monitor, "changed", G_CALLBACK(changed), a);
            g_ptr_array_add(a->monitors, monitor);
        }
    }
    a->free_known = scan->free_known;
    a->free_bytes = scan->free_bytes;
    model_filter(a);
    if (a->selection_after) {
        model_select_path(a, a->selection_after, FALSE);
        g_clear_pointer(&a->selection_after, g_free);
    }
    if (a->reveal_after) {
        for (guint i = 0; i < a->reveal_after->len; ++i)
            model_select_path(a, a->reveal_after->pdata[i], i > 0);
        g_clear_pointer(&a->reveal_after, g_ptr_array_unref);
    }
    model_places(a);
out:
    g_clear_error(&error);
}

static void load(App *a, const char *path, gboolean push, int history)
{
    char *value = absolute(path, a->location);
    if (!value) return;
    if (a->scan_cancel) {
        g_cancellable_cancel(a->scan_cancel);
        g_clear_object(&a->scan_cancel);
    }
    a->scan_cancel = g_cancellable_new();
    Scan *scan = g_new0(Scan, 1);
    scan->path = value;
    scan->watch_dirs = g_ptr_array_new_with_free_func(g_free);
    scan->serial = ++a->load_serial;
    scan->push = push;
    scan->history = history;
    GTask *task = g_task_new(NULL, a->scan_cancel, scan_done, a);
    g_task_set_task_data(task, scan, scan_free);
    g_free(a->pending_location);
    a->pending_location = g_strdup(value);
    ++a->scans;
    a->busy = a->dirty = TRUE;
    g_task_run_in_thread(task, scan_worker);
    g_object_unref(task);
}

void model_load(App *a, const char *path, gboolean push)
{
    load(a, path, push, -1);
}

void model_refresh(App *a)
{
    if (a->location && !a->pending_location) load(a, a->location, FALSE, -1);
}

void model_history(App *a, int step)
{
    int index = a->history_at + step;
    if (index >= 0 && index < (int)a->history->len)
        load(a, g_ptr_array_index(a->history, index), FALSE, index);
}

static int fuzzy(const char *label, const char *needle)
{
    if (!needle || !*needle) return 0;
    if (g_str_has_prefix(label, needle)) return 10000;
    if (strstr(label, needle)) return 9000;
    int score = 1000, run = 0;
    while (*needle) {
        gunichar c = g_utf8_get_char(needle);
        while (*label && g_utf8_get_char(label) != c) {
            label = g_utf8_next_char(label);
            score -= 4;
            run = 0;
        }
        if (!*label) return -1;
        needle = g_utf8_next_char(needle);
        label = g_utf8_next_char(label);
        score += MIN(++run, 8) * 4;
    }
    return MAX(1, score);
}

static int compare_u64(guint64 a, guint64 b)
{
    return (a > b) - (a < b);
}

static int compare_name(const Entry *a, const Entry *b)
{
    int cmp = strcmp(a->collation, b->collation);
    return cmp ? cmp : strcmp(a->path, b->path);
}

static int compare_tree(gconstpointer left, gconstpointer right)
{
    return compare_name(*(Entry *const *)left, *(Entry *const *)right);
}

static int compare(gconstpointer left, gconstpointer right, gpointer data)
{
    const Entry *a = *(Entry *const *)left, *b = *(Entry *const *)right;
    const App *app = data;
    if (a->score != b->score) return b->score - a->score;
    if (app->config.dirs_first && a->directory != b->directory) return b->directory - a->directory;
    int cmp = 0;
    switch (app->sort) {
    case SIZE: cmp = compare_u64(a->size, b->size); break;
    case TYPE: cmp = g_strcmp0(a->type, b->type); break;
    case MODIFIED: cmp = compare_u64(a->modified, b->modified); break;
    case CREATED: cmp = compare_u64(a->created, b->created); break;
    case PERMISSIONS: cmp = compare_u64(a->mode, b->mode); break;
    case OWNER: cmp = g_strcmp0(a->owner, b->owner); break;
    default: break;
    }
    if (!cmp) cmp = compare_name(a, b);
    return app->descending ? -cmp : cmp;
}

static void listing_folder_free(gpointer data)
{
    ListingFolder *folder = data;
    if (folder->refresh_source) g_source_remove(folder->refresh_source);
    if (folder->cancel) g_cancellable_cancel(folder->cancel);
    g_clear_object(&folder->cancel);
    g_clear_object(&folder->monitor);
    g_clear_pointer(&folder->entries, g_ptr_array_unref);
    g_free(folder->path);
    g_free(folder);
}

static void listing_scan_free(gpointer data)
{
    ListingScan *scan = data;
    g_free(scan->path);
    g_free(scan);
}

static void listing_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    ListingScan *scan = data;
    GError *error = NULL;
    GPtrArray *entries = enumerate(scan->path, cancel, &error);
    if (entries) g_task_return_pointer(task, entries, (GDestroyNotify)g_ptr_array_unref);
    else g_task_return_error(task, error);
}

static void listing_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    App *a = data;
    GTask *task = G_TASK(result);
    ListingScan *scan = g_task_get_task_data(task);
    --a->scans;
    ListingFolder *folder = g_hash_table_lookup(a->listing_folders, scan->path);
    if (a->quitting || !folder || folder->serial != scan->serial) return;
    g_clear_object(&folder->cancel);
    g_clear_pointer(&folder->entries, g_ptr_array_unref);
    GError *error = NULL;
    folder->entries = g_task_propagate_pointer(task, &error);
    folder->failed = error != NULL;
    if (error && a->view == TREE) model_notice(a, "%s", error->message);
    g_clear_error(&error);
    model_filter(a);
}

static gboolean listing_scan(gpointer data)
{
    ListingFolder *folder = data;
    App *a = folder->app;
    folder->refresh_source = 0;
    if (a->quitting) return G_SOURCE_REMOVE;
    if (folder->cancel) g_cancellable_cancel(folder->cancel);
    g_clear_object(&folder->cancel);
    folder->cancel = g_cancellable_new();
    ListingScan *scan = g_new(ListingScan, 1);
    scan->path = g_strdup(folder->path);
    scan->serial = folder->serial = ++a->listing_serial;
    GTask *task = g_task_new(NULL, folder->cancel, listing_done, a);
    g_task_set_task_data(task, scan, listing_scan_free);
    ++a->scans;
    g_task_run_in_thread(task, listing_worker);
    g_object_unref(task);
    return G_SOURCE_REMOVE;
}

static void listing_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                            GFileMonitorEvent event, gpointer data)
{
    (void)monitor; (void)file; (void)other; (void)event;
    ListingFolder *folder = data;
    if (folder->refresh_source) g_source_remove(folder->refresh_source);
    folder->refresh_source = g_timeout_add(100, listing_scan, folder);
}

static void listing_open(App *a, const char *path)
{
    if (g_hash_table_contains(a->listing_folders, path)) return;
    ListingFolder *folder = g_new0(ListingFolder, 1);
    folder->app = a;
    folder->path = g_strdup(path);
    GFile *file = g_file_new_for_path(path);
    folder->monitor = g_file_monitor_directory(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    g_object_unref(file);
    if (folder->monitor)
        g_signal_connect(folder->monitor, "changed", G_CALLBACK(listing_changed), folder);
    g_hash_table_insert(a->listing_folders, folder->path, folder);
    listing_scan(folder);
}

void model_listing_reset(App *a)
{
    g_ptr_array_set_size(a->sequence, 0);
    g_hash_table_remove_all(a->listing_folders);
}

gboolean model_tree_expanded(App *a, const char *path)
{
    return g_hash_table_contains(a->listing_folders, path);
}

void model_tree_expand(App *a, const char *path, gboolean open)
{
    if (open) listing_open(a, path);
    else {
        GHashTableIter it;
        const char *key;
        gsize len = strlen(path);
        g_hash_table_iter_init(&it, a->listing_folders);
        while (g_hash_table_iter_next(&it, (gpointer *)&key, NULL))
            if (g_str_has_prefix(key, path) && (key[len] == '\0' || key[len] == '/'))
                g_hash_table_iter_remove(&it);
    }
    model_filter(a);
}

static void sequence_close(App *a, int depth)
{
    for (guint i = depth; i < a->sequence->len; ++i)
        g_hash_table_remove(a->listing_folders, a->sequence->pdata[i]);
    g_ptr_array_set_size(a->sequence, depth);
}

void model_sequence_open(App *a, const Entry *entry)
{
    if (!entry || entry->parent) return;
    int depth = entry->depth;
    if (depth < (int)a->sequence->len &&
        entry->directory && !strcmp(entry->path, a->sequence->pdata[depth])) return;
    sequence_close(a, depth);
    if (entry->directory) {
        g_ptr_array_add(a->sequence, g_strdup(entry->path));
        listing_open(a, entry->path);
    }
    model_filter(a);
}

static void append_listing(App *a, GPtrArray *entries, GHashTable *visible,
                           const char *needle, int depth)
{
    if (!entries) return;
    GPtrArray *sorted = g_ptr_array_new();
    const char *branch = a->view == SEQUENCE && depth < (int)a->sequence->len ?
                         a->sequence->pdata[depth] : NULL;
    for (guint i = 0; i < entries->len; ++i) {
        Entry *e = entries->pdata[i];
        if ((!a->hidden && e->hidden) || !pick_match(&a->pick, e)) continue;
        e->score = fuzzy(e->folded, needle);
        /* Keep the open path visible so matching files can appear beneath it. */
        if (e->score < 0 && e->directory &&
            (!g_strcmp0(e->path, branch) ||
             (a->view == TREE && model_tree_expanded(a, e->path)))) e->score = 0;
        if (e->score >= 0) g_ptr_array_add(sorted, e);
    }
    g_ptr_array_sort_with_data(sorted, compare, a);
    for (guint i = 0; i < sorted->len; ++i) {
        Entry *e = sorted->pdata[i];
        e->depth = depth;
        g_ptr_array_add(a->visible, e);
        g_hash_table_insert(visible, e->path, e);
        if (!e->directory && !depth)
            a->visible_bytes += MIN(G_MAXUINT64 - a->visible_bytes, e->size);
        if (a->view == TREE && e->directory) {
            ListingFolder *folder = g_hash_table_lookup(a->listing_folders, e->path);
            if (folder) append_listing(a, folder->entries, visible, needle, depth + 1);
        }
    }
    g_ptr_array_unref(sorted);
}

static void append_sequence(App *a, GHashTable *visible, const char *needle)
{
    for (guint i = 0; i < a->sequence->len; ++i) {
        const char *path = a->sequence->pdata[i];
        Entry *entry = g_hash_table_lookup(visible, path);
        if (!entry || !entry->directory) break;
        ListingFolder *folder = g_hash_table_lookup(a->listing_folders, path);
        ListingColumn column = {.path = path, .start = a->visible->len,
            .loading = folder->cancel && !folder->entries, .failed = folder->failed};
        append_listing(a, folder->entries, visible, needle, i + 1);
        column.count = a->visible->len - column.start;
        g_array_append_val(a->listing_columns, column);
    }
}

void model_filter(App *a)
{
    g_ptr_array_set_size(a->visible, 0);
    g_array_set_size(a->listing_columns, 0);
    a->visible_bytes = 0;
    char *needle = a->query ? g_utf8_casefold(a->query, -1) : NULL;
    GHashTable *visible = g_hash_table_new(g_str_hash, g_str_equal);
    if (a->parent_entry) entry_free(a->parent_entry);
    a->parent_entry = NULL;
    if (a->show_parent && a->location && g_path_is_absolute(a->location) &&
        strcmp(a->location, "/") && (!needle || !*needle)) {
        Entry *parent = a->parent_entry = g_new0(Entry, 1);
        parent->path = g_path_get_dirname(a->location);
        parent->name = g_strdup("..");
        parent->label = g_strdup("..");
        parent->content_type = g_strdup("inode/directory");
        parent->directory = parent->parent = TRUE;
        g_ptr_array_add(a->visible, parent);
        g_hash_table_insert(visible, parent->path, parent);
    }
    append_listing(a, a->entries, visible, needle, 0);
    if (a->view == SEQUENCE) {
        ListingColumn root = {.path = a->location, .count = a->visible->len, .loading = a->busy};
        g_array_append_val(a->listing_columns, root);
        append_sequence(a, visible, needle);
    }
    GHashTableIter it;
    gpointer path;
    guint selected = g_hash_table_size(a->selected);
    g_hash_table_iter_init(&it, a->selected);
    while (g_hash_table_iter_next(&it, &path, NULL))
        if (!g_hash_table_contains(visible, path)) g_hash_table_iter_remove(&it);
    if (selected != g_hash_table_size(a->selected)) a->inspector_override = -1;
    if (a->cursor && !g_hash_table_contains(visible, a->cursor)) g_clear_pointer(&a->cursor, g_free);
    if (a->anchor && !g_hash_table_contains(visible, a->anchor)) g_clear_pointer(&a->anchor, g_free);
    g_hash_table_unref(visible);
    g_free(needle);
    a->dirty = TRUE;
}

void model_sort(App *a, Column col)
{
    a->descending = a->sort == col && !a->descending;
    a->sort = col;
    model_filter(a);
    state_write(a, SAVE_SORT, NAME);
}

int model_index(App *a, const char *path)
{
    for (guint i = 0; path && i < a->visible->len; ++i) {
        Entry *e = g_ptr_array_index(a->visible, i);
        if (!strcmp(path, e->path)) return i;
    }
    return -1;
}

Entry *model_entry(App *a, const char *path)
{
    int i = model_index(a, path);
    return i >= 0 ? g_ptr_array_index(a->visible, i) : NULL;
}

Entry *model_cursor(App *a)
{
    Entry *e = model_entry(a, a->cursor);
    return e && g_hash_table_contains(a->selected, e->path) ? e : NULL;
}

Entry *model_single_selection(App *a)
{
    if (g_hash_table_size(a->selected) != 1) return NULL;
    GHashTableIter it;
    gpointer path;
    g_hash_table_iter_init(&it, a->selected);
    g_hash_table_iter_next(&it, &path, NULL);
    return model_entry(a, path);
}

void model_clear_selection(App *a)
{
    g_hash_table_remove_all(a->selected);
    g_clear_pointer(&a->cursor, g_free);
    g_clear_pointer(&a->anchor, g_free);
    a->inspector_override = -1;
    a->dirty = TRUE;
}

void model_select(App *a, int index, gboolean toggle, gboolean extend)
{
    if (index < 0 || index >= (int)a->visible->len) return;
    Entry *e = g_ptr_array_index(a->visible, index);
    if (e->parent) toggle = extend = FALSE;
    else if (a->parent_entry) g_hash_table_remove(a->selected, a->parent_entry->path);
    if (a->pick.mode != BROWSE && !a->pick.multiple) toggle = extend = FALSE;
    if (toggle || extend || g_hash_table_size(a->selected) != 1 ||
        !g_hash_table_contains(a->selected, e->path)) a->inspector_override = -1;
    if (!toggle) g_hash_table_remove_all(a->selected);
    int anchor = extend ? model_index(a, a->anchor) : -1;
    if (anchor >= 0 && (a->view != SEQUENCE || ((Entry *)a->visible->pdata[anchor])->depth == e->depth)) {
        for (int n = MIN(anchor, index); n <= MAX(anchor, index); ++n) {
            Entry *row = g_ptr_array_index(a->visible, n);
            if (!row->parent) g_hash_table_add(a->selected, g_strdup(row->path));
        }
    } else {
        g_free(a->anchor);
        a->anchor = g_strdup(e->path);
        if (toggle && g_hash_table_contains(a->selected, e->path))
            g_hash_table_remove(a->selected, e->path);
        else
            g_hash_table_add(a->selected, g_strdup(e->path));
    }
    g_free(a->cursor);
    a->cursor = g_strdup(e->path);
    if (a->pick.mode == SAVE_FILE && !e->directory) {
        g_free(a->pick.name);
        a->pick.name = g_strdup(e->label);
    }
    a->dirty = TRUE;
}

void model_select_path(App *a, const char *path, gboolean toggle)
{
    int i = model_index(a, path);
    if (i < 0 && !a->hidden) {
        for (guint n = 0; n < a->entries->len; ++n) {
            Entry *e = g_ptr_array_index(a->entries, n);
            if (!strcmp(e->path, path) && e->hidden) {
                a->hidden = TRUE;
                model_filter(a);
                i = model_index(a, path);
                break;
            }
        }
    }
    model_select(a, i, toggle, FALSE);
}

void model_select_all(App *a)
{
    if (a->pick.mode != BROWSE && !a->pick.multiple) return;
    if (a->parent_entry) g_hash_table_remove(a->selected, a->parent_entry->path);
    for (guint i = 0; i < a->visible->len; ++i) {
        Entry *e = g_ptr_array_index(a->visible, i);
        if (!e->parent) g_hash_table_add(a->selected, g_strdup(e->path));
    }
    a->inspector_override = -1;
    if (!a->cursor && a->visible->len) a->cursor = g_strdup(((Entry *)a->visible->pdata[0])->path);
    a->dirty = TRUE;
}

void model_move_cursor(App *a, int step, gboolean extend)
{
    if (!a->visible->len) return;
    int i = model_index(a, a->cursor);
    i = i < 0 ? (step < 0 ? (int)a->visible->len - 1 : 0) :
                CLAMP(i + step, 0, (int)a->visible->len - 1);
    model_select(a, i, FALSE, extend);
}

GPtrArray *model_selection(App *a)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < a->visible->len; ++i) {
        Entry *e = g_ptr_array_index(a->visible, i);
        if (!e->parent && g_hash_table_contains(a->selected, e->path)) g_ptr_array_add(out, g_strdup(e->path));
    }
    return out;
}

guint64 model_selected_bytes(App *a)
{
    guint remaining = g_hash_table_size(a->selected);
    guint64 total = 0;
    for (guint i = 0; remaining && i < a->visible->len; ++i) {
        Entry *entry = a->visible->pdata[i];
        if (!g_hash_table_contains(a->selected, entry->path)) continue;
        if (!entry->directory) total += MIN(G_MAXUINT64 - total, entry->size);
        --remaining;
    }
    return total;
}

void model_favorite(App *a, const char *input, const char *label)
{
    char *path = absolute(input, a->location);
    if (!path) return;
    for (guint i = 0; i < a->favorites->len; ++i) {
        Place *p = g_ptr_array_index(a->favorites, i);
        if (!strcmp(p->path, path)) {
            if (label && *label) {
                g_free(p->label);
                p->label = g_strdup(label);
            }
            g_free(path);
            a->dirty = TRUE;
            return;
        }
    }
    char *name = !strcmp(path, TRASH) ? g_strdup("Trash") : g_filename_display_basename(path);
    add_place(a->favorites, path, label && *label ? label : name, 0, FALSE, FALSE, FALSE, NULL);
    g_free(name);
    g_free(path);
    a->dirty = TRUE;
}

static void append_tree(App *a, const char *path, const char *label, int depth, gboolean symlink)
{
    if (depth > 24 || a->places->len > 3000) return;
    gboolean expanded = !symlink && g_hash_table_contains(a->expanded, path);
    add_place(a->places, path, label, depth, expanded, symlink, FALSE, NULL);
    if (!expanded) return;
    GPtrArray *children = enumerate(path, NULL, NULL);
    if (!children) return;
    g_ptr_array_sort(children, compare_tree);
    for (guint i = 0; i < children->len; ++i) {
        Entry *e = g_ptr_array_index(children, i);
        if (e->directory && (!e->hidden || a->config.hidden))
            append_tree(a, e->path, e->label, depth + 1, e->symlink);
    }
    g_ptr_array_unref(children);
}

static void add_udisks_devices(App *a, GHashTable *devices)
{
    GDBusConnection *system = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!system) return;
    GVariant *reply = g_dbus_connection_call_sync(system, "org.freedesktop.UDisks2",
        "/org/freedesktop/UDisks2", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 280, NULL, NULL);
    g_object_unref(system);
    if (!reply) return;
    GVariant *objects = g_variant_get_child_value(reply, 0);
    GVariantIter it;
    g_variant_iter_init(&it, objects);
    GVariant *properties;
    const char *object;
    while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &object, &properties)) {
        (void)object;
        GVariant *block = g_variant_lookup_value(properties, "org.freedesktop.UDisks2.Block", G_VARIANT_TYPE_VARDICT);
        GVariant *fs = g_variant_lookup_value(properties, "org.freedesktop.UDisks2.Filesystem", G_VARIANT_TYPE_VARDICT);
        if (block && fs) {
            const char *device = NULL, *label = NULL, *usage = NULL;
            gboolean ignore = FALSE;
            g_variant_lookup(block, "PreferredDevice", "^&ay", &device);
            g_variant_lookup(block, "IdLabel", "&s", &label);
            g_variant_lookup(block, "IdUsage", "&s", &usage);
            g_variant_lookup(block, "HintIgnore", "b", &ignore);
            GVariant *points = g_variant_lookup_value(fs, "MountPoints", G_VARIANT_TYPE("aay"));
            if (!ignore && device && g_str_has_prefix(device, "/dev/") &&
                !g_str_has_prefix(device, "/dev/loop") &&
                !g_strcmp0(usage, "filesystem") && (!points || !g_variant_n_children(points)) &&
                !g_hash_table_contains(devices, device)) {
                char *name = label && *label ? g_strdup(label) : g_path_get_basename(device);
                add_place(a->places, NULL, name, 0, FALSE, FALSE, TRUE, device);
                g_hash_table_add(devices, g_strdup(device));
                g_free(name);
            }
            g_clear_pointer(&points, g_variant_unref);
        }
        g_clear_pointer(&block, g_variant_unref);
        g_clear_pointer(&fs, g_variant_unref);
        g_variant_unref(properties);
    }
    g_variant_unref(objects);
    g_variant_unref(reply);
}

static void add_mounts(App *a)
{
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GHashTable *devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *mounts = g_volume_monitor_get_mounts(a->volumes);
    for (GList *it = mounts; it; it = it->next) {
        GMount *mount = it->data;
        if (g_mount_is_shadowed(mount)) continue;
        GFile *root = g_mount_get_root(mount);
        char *path = g_file_get_path(root);
        if (path && strcmp(path, "/") && !g_hash_table_contains(seen, path)) {
            char *name = g_mount_get_name(mount);
            GVolume *volume = g_mount_get_volume(mount);
            char *device = volume ? g_volume_get_identifier(volume, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE) : NULL;
            add_place(a->places, path, name, 0, FALSE, FALSE, TRUE, device);
            g_hash_table_add(seen, g_strdup(path));
            g_clear_object(&volume);
            g_free(device);
            g_free(name);
        }
        g_free(path);
        g_object_unref(root);
    }
    g_list_free_full(mounts, g_object_unref);
    GList *entries = g_unix_mount_entries_get(NULL);
    for (GList *it = entries; it; it = it->next) {
        GUnixMountEntry *mount = it->data;
        const char *path = g_unix_mount_entry_get_mount_path(mount);
        if (!strcmp(path, "/") || g_hash_table_contains(seen, path)) continue;
        if (!g_unix_mount_entry_guess_should_display(mount) &&
            !g_str_has_prefix(path, "/mnt/") && !g_str_has_prefix(path, "/media/")) continue;
        char *label = g_unix_mount_entry_guess_name(mount);
        const char *device = g_unix_mount_entry_get_device_path(mount);
        add_place(a->places, path, label, 0, FALSE, FALSE, TRUE,
                  g_str_has_prefix(device, "/dev/") ? device : NULL);
        g_hash_table_add(seen, g_strdup(path));
        g_free(label);
    }
    g_list_free_full(entries, (GDestroyNotify)g_unix_mount_entry_free);
    GList *volumes = g_volume_monitor_get_volumes(a->volumes);
    for (GList *it = volumes; it; it = it->next) {
        GVolume *volume = it->data;
        GMount *mount = g_volume_get_mount(volume);
        if (mount) {
            g_object_unref(mount);
            continue;
        }
        if (!g_volume_can_mount(volume)) continue;
        char *device = g_volume_get_identifier(volume, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE);
        if (device && !g_hash_table_contains(devices, device)) {
            char *label = g_volume_get_name(volume);
            add_place(a->places, NULL, label, 0, FALSE, FALSE, TRUE, device);
            g_hash_table_add(devices, g_strdup(device));
            g_free(label);
        }
        g_free(device);
    }
    g_list_free_full(volumes, g_object_unref);
    add_udisks_devices(a, devices);
    g_hash_table_unref(devices);
    g_hash_table_unref(seen);
}

void model_places(App *a)
{
    g_ptr_array_set_size(a->places, 0);
    char *label = !strcmp(a->config.root, g_get_home_dir()) ?
                  g_strdup("Home") : g_filename_display_basename(a->config.root);
    append_tree(a, a->config.root, label, 0, FALSE);
    g_free(label);
    if (strcmp(a->config.root, "/")) append_tree(a, "/", "File system", 0, FALSE);
    if (a->config.show_mounts) add_mounts(a);
    a->dirty = TRUE;
}

void model_expand(App *a, const char *path)
{
    if (!path) return;
    if (!g_hash_table_remove(a->expanded, path)) g_hash_table_add(a->expanded, g_strdup(path));
    model_places(a);
}

static void mount_changed(GObject *monitor, gpointer mount, gpointer data)
{
    (void)monitor; (void)mount;
    model_places(data);
}

static void unix_mount_changed(GObject *monitor, gpointer data)
{
    (void)monitor;
    model_places(data);
}

void model_init(App *a)
{
    a->entries = g_ptr_array_new_with_free_func(entry_free);
    a->visible = g_ptr_array_new();
    a->favorites = g_ptr_array_new_with_free_func(place_free);
    a->places = g_ptr_array_new_with_free_func(place_free);
    a->history = g_ptr_array_new_with_free_func(g_free);
    a->undo = g_ptr_array_new_with_free_func((GDestroyNotify)job_free);
    a->monitors = g_ptr_array_new_with_free_func(g_object_unref);
    a->selected = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    a->expanded = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    a->listing_folders = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, listing_folder_free);
    a->sequence = g_ptr_array_new_with_free_func(g_free);
    a->listing_columns = g_array_new(FALSE, FALSE, sizeof(ListingColumn));
    a->outputs = g_ptr_array_new_with_free_func(g_free);
    a->child_cancel = g_cancellable_new();
    a->history_at = -1;
    a->result = 1;
    a->volumes = g_volume_monitor_get();
    a->mount_monitor = G_OBJECT(g_unix_mount_monitor_get());
    g_signal_connect(a->volumes, "mount-added", G_CALLBACK(mount_changed), a);
    g_signal_connect(a->volumes, "mount-removed", G_CALLBACK(mount_changed), a);
    g_signal_connect(a->volumes, "volume-added", G_CALLBACK(mount_changed), a);
    g_signal_connect(a->volumes, "volume-removed", G_CALLBACK(mount_changed), a);
    g_signal_connect(a->mount_monitor, "mounts-changed", G_CALLBACK(unix_mount_changed), a);
    g_hash_table_add(a->expanded, g_strdup(a->config.root));
    state_read(a);
    model_places(a);
}

void model_clear(App *a)
{
    g_clear_object(&a->state_monitor);
    if (a->refresh_source) g_source_remove(a->refresh_source);
    if (a->scan_cancel) g_cancellable_cancel(a->scan_cancel);
    g_clear_object(&a->scan_cancel);
    if (a->volumes) g_signal_handlers_disconnect_by_data(a->volumes, a);
    g_clear_object(&a->volumes);
    if (a->mount_monitor) g_signal_handlers_disconnect_by_data(a->mount_monitor, a);
    g_clear_object(&a->mount_monitor);
    g_ptr_array_unref(a->monitors);
    model_listing_reset(a);
    g_cancellable_cancel(a->child_cancel);
    while (a->scans || a->children) g_main_context_iteration(NULL, TRUE);
    g_clear_object(&a->child_cancel);
    g_ptr_array_unref(a->entries); g_ptr_array_unref(a->visible);
    g_hash_table_unref(a->listing_folders);
    g_ptr_array_unref(a->sequence);
    g_array_unref(a->listing_columns);
    if (a->parent_entry) entry_free(a->parent_entry);
    g_ptr_array_unref(a->favorites); g_ptr_array_unref(a->places); g_ptr_array_unref(a->history);
    g_ptr_array_unref(a->undo);
    g_hash_table_unref(a->selected); g_hash_table_unref(a->expanded);
    g_ptr_array_unref(a->outputs);
    g_clear_pointer(&a->reveal_after, g_ptr_array_unref);
    g_clear_pointer(&a->bulk, g_ptr_array_unref);
    if (a->deferred) job_free(a->deferred);
    if (a->purge) job_free(a->purge);
    g_free(a->state_path); g_free(a->location); g_free(a->pending_location);
    g_free(a->selection_after); g_free(a->cursor); g_free(a->anchor);
    g_free(a->notice); g_free(a->query); g_free(a->field_path); g_free(a->confirm_path);
    g_free(a->config_path);
}
