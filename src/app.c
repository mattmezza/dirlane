#include "dirlane.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void error_notice(App *app, GError *error)
{
    if (error) {
        char *message = g_utf8_make_valid(error->message, -1);
        model_notice(app, "%s", message);
        g_free(message);
        g_error_free(error);
    }
}

void app_spawn(const char *const *argv, const char *cwd, App *app)
{
    GError *error = NULL;
    if (argv && *argv) g_spawn_async(cwd, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error);
    if (error && app) error_notice(app, error);
    else if (error) {
        g_printerr("dirlane: %s\n", error->message);
        g_error_free(error);
    }
}

static void run(App *app, const char *command_line, const char *cwd, const char *extra)
{
    if (!command_line || !*command_line) return;
    GError *error = NULL;
    char **argv = NULL;
    int argc;
    if (!g_shell_parse_argv(command_line, &argc, &argv, &error)) {
        error_notice(app, error);
        return;
    }
    if (extra) {
        argv = g_realloc_n(argv, argc + 2, sizeof(char *));
        argv[argc++] = g_strdup(extra);
        argv[argc] = NULL;
    }
    app_spawn((const char *const *)argv, cwd, app);
    g_strfreev(argv);
}

static gboolean browsing(App *app)
{
    return app->location && strcmp(app->location, TRASH);
}

void app_field(App *app, Field field, const char *value, const char *target)
{
    char *path = g_strdup(target);
    char *text = g_strdup(value ? value : "");
    g_free(app->field_path);
    app->field_path = path;
    app->field = field;
    g_strlcpy(app->edit, text, sizeof app->edit);
    g_free(text);
    app->focus_edit = TRUE;
    app->dirty = TRUE;
}

static void end_field(App *app)
{
    app->field = NORMAL;
    app->focus_edit = FALSE;
    g_clear_pointer(&app->field_path, g_free);
    app->dirty = TRUE;
}

static void end_create(App *app, gboolean discard)
{
    if (!app->creating) return;
    struct stat st;
    if (discard && app->field_path && !g_lstat(app->field_path, &st) &&
        st.st_dev == app->new_dev && st.st_ino == app->new_ino) {
        g_rmdir(app->field_path);
        model_refresh(app);
    }
    app->creating = FALSE;
}

static void new_folder(App *app)
{
    if (!browsing(app)) return;
    if (app->creating) end_create(app, TRUE);
    char *name = NULL, *path = NULL;
    for (unsigned i = 1; i < 10000; ++i) {
        g_free(name); g_free(path);
        name = i == 1 ? g_strdup("New Folder") : g_strdup_printf("New Folder %u", i);
        path = g_build_filename(app->location, name, NULL);
        if (g_mkdir(path, 0777) == 0) {
            struct stat st;
            if (!g_lstat(path, &st)) {
                app->creating = TRUE;
                app->new_dev = st.st_dev;
                app->new_ino = st.st_ino;
            }
            g_free(app->selection_after);
            app->selection_after = g_strdup(path);
            app_field(app, NEW_FOLDER, name, path);
            model_refresh(app);
            break;
        }
        if (errno != EEXIST) {
            model_notice(app, "%s", g_strerror(errno));
            break;
        }
    }
    g_free(name); g_free(path);
}

void app_submit(App *app)
{
    if (app->field == NORMAL) return;
    Field field = app->field;
    if (field == LOCATION) {
        char *path = absolute(app->edit, app->location);
        if (!path) {
            model_notice(app, "Enter a folder path.");
            return;
        }
        if (g_file_test(path, G_FILE_TEST_IS_DIR) || !strcmp(path, TRASH)) model_load(app, path, TRUE);
        else {
            struct stat st;
            if (!g_lstat(path, &st)) app_reveal(app, path, FALSE);
            else model_load(app, path, TRUE);
        }
        g_free(path);
    } else if (field == SEARCH) {
        g_free(app->query);
        app->query = g_strdup(app->edit);
        model_filter(app);
        if (!app->cursor && app->visible->len) model_select(app, 0, FALSE, FALSE);
    } else if (field == RENAME || field == NEW_FOLDER) {
        char *name = g_filename_from_utf8(app->edit, -1, NULL, NULL, NULL), *path = NULL;
        GError *error = NULL;
        if (!file_rename(app->field_path, name, &path, &error)) {
            error_notice(app, error);
            g_free(name);
            return;
        }
        g_free(name);
        g_free(app->selection_after);
        app->selection_after = path;
        end_create(app, FALSE);
        model_notice(app, NULL);
        model_refresh(app);
    } else if (field == FAVORITE_NAME) {
        if (!*app->edit) {
            model_notice(app, "Enter a name for the favorite.");
            return;
        }
        state_favorite(app, app->field_path, app->edit);
    } else if (field == SAVE_NAME) {
        g_free(app->pick.name);
        app->pick.name = g_strdup(app->edit);
        end_field(app);
        app_accept(app);
        return;
    } else if (field == BULK_EDIT && app->bulk) {
        if (app->bulk_rule != BULK_NO_RULE) {
            bulk_set_rule(&app->bulk_rules, app->bulk_rule, app->edit);
        } else if (app->bulk_edit >= 0) {
            guint index = app->bulk_edit;
            end_field(app);
            bulk_rebuild(app, FALSE);
            Rename *row = app->bulk->pdata[index];
            if (strcmp(row->name, app->edit)) bulk_set_name(app, index, app->edit);
            return;
        }
    }
    end_field(app);
}

void app_escape(App *app)
{
    if (app->deferred || app->confirm_path || app->purge) {
        app_cancel_dialog(app);
        return;
    }
    if (app->field != NORMAL) {
        gboolean bulk_editing = app->field == BULK_EDIT;
        if (app->field == SEARCH) {
            g_clear_pointer(&app->query, g_free);
            model_filter(app);
        }
        end_create(app, TRUE);
        end_field(app);
        if (bulk_editing) bulk_rebuild(app, FALSE);
    } else if (app->bulk) {
        g_clear_pointer(&app->bulk, g_ptr_array_unref);
        app->dirty = TRUE;
    } else if (app->query) {
        g_clear_pointer(&app->query, g_free);
        model_filter(app);
    } else if (app->pick.mode != BROWSE) {
        app_quit(app, 1);
    } else {
        model_clear_selection(app);
        model_notice(app, NULL);
    }
}

void app_cancel_dialog(App *app)
{
    g_clear_pointer(&app->deferred, job_free);
    g_clear_pointer(&app->confirm_path, g_free);
    g_clear_pointer(&app->purge, job_free);
    app->dirty = TRUE;
}

void app_quit(App *app, int result)
{
    app->result = result;
    if (app->job) {
        app->close_after_job = TRUE;
        job_cancel(app);
        return;
    }
    end_create(app, TRUE);
    app->quitting = TRUE;
    if (app->loop) g_main_loop_quit(app->loop);
}

void app_open_with(App *app, Entry *entry, GAppInfo *handler)
{
    GError *error = NULL;
    GFile *file = g_file_new_for_path(entry->path);
    if (handler) {
        GList files = {.data = file};
        g_app_info_launch(handler, &files, NULL, &error);
    } else {
        char *uri = g_file_get_uri(file);
        if (!g_app_info_launch_default_for_uri(uri, NULL, &error)) {
            g_clear_error(&error);
            const char *argv[] = {"xdg-open", entry->path, NULL};
            app_spawn(argv, NULL, app);
        }
        g_free(uri);
    }
    g_object_unref(file);
    error_notice(app, error);
}

void app_open(App *app, Entry *entry, gboolean activate)
{
    if (!entry) {
        if (app->pick.mode != BROWSE) app_accept(app);
        return;
    }
    if (entry->directory) {
        if (strcmp(app->location, TRASH)) model_load(app, entry->path, TRUE);
        return;
    }
    if (app->pick.mode == BROWSE) {
        if (strcmp(app->location, TRASH)) app_open_with(app, entry, NULL);
    } else if (activate && app->pick.mode != OPEN_FOLDER && app->pick.mode != EXTRACT_FOLDER) {
        app_accept(app);
    }
}

static char *picked_folder(App *app)
{
    Entry *e = model_cursor(app);
    return g_strdup(e && e->directory ? e->path : app->location);
}

void app_accept(App *app)
{
    if (!browsing(app) || app->pick.mode == BROWSE) return;
    g_ptr_array_set_size(app->outputs, 0);
    if (app->pick.mode == SAVE_FILE) {
        if (app->field == SAVE_NAME) {
            g_free(app->pick.name);
            app->pick.name = g_strdup(app->edit);
            end_field(app);
        }
        char *name = app->pick.name ? g_filename_from_utf8(app->pick.name, -1, NULL, NULL, NULL) : NULL;
        if (!valid_name(name)) {
            model_notice(app, "Enter a valid file name.");
            app_field(app, SAVE_NAME, app->pick.name, NULL);
            g_free(name);
            return;
        }
        Entry *entry = model_cursor(app);
        const char *folder = app->location;
        g_autofree char *parent = NULL;
        if ((app->view == SEQUENCE || app->view == TREE) && entry && !entry->parent) {
            if (entry->directory) folder = entry->path;
            else if (entry->depth) folder = parent = g_path_get_dirname(entry->path);
        }
        char *path = g_build_filename(folder, name, NULL);
        g_free(name);
        struct stat info;
        if (!g_lstat(path, &info)) {
            if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
                model_notice(app, "A folder already has that name.");
                g_free(path);
                return;
            }
            g_free(app->confirm_path);
            app->confirm_path = path;
            app->dirty = TRUE;
            return;
        }
        if (errno != ENOENT) {
            model_notice(app, "%s", g_strerror(errno));
            g_free(path);
            return;
        }
        g_ptr_array_add(app->outputs, path);
    } else if (app->pick.mode == OPEN_FOLDER || app->pick.mode == EXTRACT_FOLDER) {
        if (app->pick.multiple) {
            GPtrArray *selected = model_selection(app);
            for (guint i = 0; i < selected->len; ++i) {
                if (g_file_test(selected->pdata[i], G_FILE_TEST_IS_DIR))
                    g_ptr_array_add(app->outputs, g_strdup(selected->pdata[i]));
            }
            g_ptr_array_unref(selected);
        }
        if (!app->outputs->len) g_ptr_array_add(app->outputs, picked_folder(app));
    } else {
        GPtrArray *selected = model_selection(app);
        for (guint i = 0; i < selected->len; ++i) {
            Entry *e = model_entry(app, selected->pdata[i]);
            if (e && !e->directory && g_file_test(e->path, G_FILE_TEST_EXISTS))
                g_ptr_array_add(app->outputs, g_strdup(e->path));
        }
        g_ptr_array_unref(selected);
        if (!app->outputs->len) {
            Entry *e = model_cursor(app);
            if (e && e->directory) app_open(app, e, FALSE);
            else model_notice(app, "Select a file to open.");
            return;
        }
    }
    app_quit(app, 0);
}

void app_job_policy(App *app, Conflict policy)
{
    if (app->confirm_path) {
        if (policy == REPLACE) {
            g_ptr_array_add(app->outputs, g_steal_pointer(&app->confirm_path));
            app_quit(app, 0);
        } else {
            g_clear_pointer(&app->confirm_path, g_free);
            app->dirty = TRUE;
        }
    } else if (app->deferred) {
        app->deferred->conflict = policy;
        job_start(app, g_steal_pointer(&app->deferred));
    }
}

static void ask_or_start(App *app, Job *job, gboolean conflict)
{
    if (app->job || app->deferred) {
        model_notice(app, "An operation is already running.");
        job_free(job);
    } else if (conflict && app->config.ask_conflicts) {
        app->deferred = job;
        app->dirty = TRUE;
    } else job_start(app, job);
}

void app_paste_paths(App *app, GPtrArray *paths, gboolean move, const char *target)
{
    if (!target) target = app->location;
    if (!target || !strcmp(target, TRASH) || !paths->len) {
        g_ptr_array_unref(paths);
        return;
    }
    gboolean conflict = FALSE;
    for (guint i = 0; i < paths->len; ++i) {
        char *base = g_path_get_basename(paths->pdata[i]);
        char *to = g_build_filename(target, base, NULL);
        struct stat st;
        if (g_lstat(to, &st) == 0 && (!move || strcmp(to, paths->pdata[i]))) conflict = TRUE;
        g_free(base); g_free(to);
    }
    ask_or_start(app, job_new(move ? MOVE : COPY, target, paths, app->config.conflict), conflict);
}

void app_archive(App *app, const char *target, GPtrArray *paths)
{
    Conflict choice = app->config.ask_conflicts ? KEEP_BOTH : app->config.conflict;
    if (paths->len && target && strcmp(target, TRASH)) job_start(app, job_new(EXTRACT, target, paths, choice));
    else g_ptr_array_unref(paths);
}

void app_zip(App *app)
{
    if (app->pick.mode != BROWSE || !browsing(app)) return;
    GPtrArray *paths = model_selection(app);
    if (paths->len >= 2) job_start(app, job_new(ZIP, NULL, paths, KEEP_BOTH));
    else g_ptr_array_unref(paths);
}

typedef struct {
    App *app;
    GPtrArray *paths;
} ExtractRequest;

static void folder_done(GObject *source, GAsyncResult *result, gpointer data)
{
    ExtractRequest *request = data;
    GBytes *out = NULL;
    GError *error = NULL;
    GSubprocess *child = G_SUBPROCESS(source);
    gboolean finished = g_subprocess_communicate_finish(child, result, &out, NULL, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) g_subprocess_force_exit(child);
    if (finished &&
        g_subprocess_get_successful(child) && out) {
        gsize size;
        const char *text = g_bytes_get_data(out, &size);
        if (size >= 2 && text[size - 1] == 0 && text[0] && !request->app->quitting) {
            app_archive(request->app, text, g_steal_pointer(&request->paths));
        }
    }
    g_clear_pointer(&request->paths, g_ptr_array_unref);
    g_clear_pointer(&out, g_bytes_unref);
    g_clear_error(&error);
    --request->app->children;
    g_free(request);
}

void app_extract_to(App *app)
{
    if (!browsing(app)) return;
    GPtrArray *paths = model_selection(app);
    if (!paths->len) {
        g_ptr_array_unref(paths);
        return;
    }
    char *parent = host_parent_id(app->host);
    const char *argv[] = {executable, "--new-window", "pick", "--extract-folder", "--title",
                          "Extract in folder…", "--accept", "Extract", "--from", app->location, "--parent", parent, NULL};
    GError *error = NULL;
    GSubprocess *child = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error);
    if (child) {
        ExtractRequest *request = g_new(ExtractRequest, 1);
        *request = (ExtractRequest){app, paths};
        ++app->children;
        g_subprocess_communicate_async(child, NULL, app->child_cancel, folder_done, request);
        g_object_unref(child);
    } else {
        g_ptr_array_unref(paths);
        error_notice(app, error);
    }
    g_free(parent);
}

void app_restore(App *app, GPtrArray *paths)
{
    Job *job = job_new(RESTORE, NULL, NULL, app->config.conflict);
    job->trash_records = g_ptr_array_new_with_free_func(rename_free);
    gboolean conflict = FALSE;
    for (guint i = 0; i < paths->len; ++i) {
        Entry *e = model_entry(app, paths->pdata[i]);
        if (!e || !e->original || !e->trash_info) continue;
        Rename *r = rename_new(e->path, e->original);
        r->random = g_strdup(e->trash_info);
        g_ptr_array_add(job->trash_records, r);
        g_ptr_array_add(job->paths, g_strdup(e->path));
        struct stat st;
        if (!g_lstat(e->original, &st)) conflict = TRUE;
    }
    g_ptr_array_unref(paths);
    if (job->paths->len) ask_or_start(app, job, conflict);
    else {
        job_free(job);
        model_notice(app, "The selected item has no original path.");
    }
}

typedef struct {
    App *app;
    char *device;
    gboolean mounting;
} MountRequest;

void app_trash_confirm(App *app, gboolean empty)
{
    if (app->pick.mode != BROWSE || g_strcmp0(app->location, TRASH) ||
        app->pending_location || app->job || app->purge) return;
    Job *job = job_new(PURGE, NULL, NULL, SKIP);
    job->purge = g_ptr_array_new_with_free_func(trash_item_free);
    for (guint i = 0; i < app->entries->len; ++i) {
        Entry *entry = app->entries->pdata[i];
        if (!empty && !g_hash_table_contains(app->selected, entry->path)) continue;
        TrashItem *item = g_new(TrashItem, 1);
        *item = (TrashItem){g_strdup(entry->trash_info), entry->inode, entry->device};
        g_ptr_array_add(job->purge, item);
        g_ptr_array_add(job->paths, g_strdup(entry->path));
    }
    if (!job->paths->len) {
        job_free(job);
        return;
    }
    app->purge = job;
    app->empty_trash = empty;
    app->dirty = TRUE;
}

void app_trash_delete(App *app)
{
    if (app->purge) job_start(app, g_steal_pointer(&app->purge));
}

static void mount_done(GObject *source, GAsyncResult *result, gpointer data)
{
    MountRequest *request = data;
    App *app = request->app;
    GSubprocess *op = G_SUBPROCESS(source);
    char *out = NULL, *err = NULL;
    GError *error = NULL;
    gboolean finished = g_subprocess_communicate_utf8_finish(op, result, &out, &err, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) g_subprocess_force_exit(op);
    if (finished && g_subprocess_get_successful(op)) {
        model_places(app);
        if (request->mounting) {
            for (guint i = 0; i < app->places->len; ++i) {
                Place *place = app->places->pdata[i];
                if (!g_strcmp0(place->device, request->device) && place->path) {
                    model_load(app, place->path, TRUE);
                    break;
                }
            }
        }
        if (out && *out) model_notice(app, "%s", g_strstrip(out));
    } else if (finished) {
        model_notice(app, "%s", err && *err ? g_strstrip(err) : "Could not change the volume mount.");
    } else if (!app->quitting) {
        error_notice(app, g_steal_pointer(&error));
    }
    g_clear_error(&error);
    g_free(out);
    g_free(err);
    g_free(request->device);
    g_free(request);
    --app->children;
}

void app_toggle_mount(App *app, const char *device)
{
    for (guint i = 0; device && i < app->places->len; ++i) {
        Place *place = app->places->pdata[i];
        if (g_strcmp0(place->device, device)) continue;
        gboolean mounting = place->path == NULL;
        const char *argv[] = {"udisksctl", mounting ? "mount" : "unmount", "--block-device", device, NULL};
        GError *error = NULL;
        GSubprocess *op = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
        if (op) {
            MountRequest *request = g_new(MountRequest, 1);
            *request = (MountRequest){app, g_strdup(device), mounting};
            ++app->children;
            model_notice(app, "%s volume…", mounting ? "Mounting" : "Unmounting");
            g_subprocess_communicate_utf8_async(op, NULL, app->child_cancel, mount_done, request);
            g_object_unref(op);
        } else error_notice(app, error);
        return;
    }
}

static void undo(App *app)
{
    if (!app->undo->len || app->job) {
        model_notice(app, "No recent operation to undo.");
        return;
    }
    Job *job = g_ptr_array_steal_index(app->undo, app->undo->len - 1);
    if (job->kind == REMOVE) {
        Job *restore = job_new(RESTORE, NULL, NULL, app->config.conflict);
        restore->trash_records = g_steal_pointer(&job->trash_records);
        gboolean conflict = FALSE;
        for (guint i = 0; restore->trash_records && i < restore->trash_records->len; ++i) {
            Rename *record = restore->trash_records->pdata[i];
            struct stat st;
            if (!g_lstat(record->name, &st)) conflict = TRUE;
            g_ptr_array_add(restore->paths, g_strdup(record->path));
        }
        if (restore->paths->len) ask_or_start(app, restore, conflict);
        else {
            job_free(restore);
            if (g_strcmp0(app->location, TRASH)) model_load(app, TRASH, TRUE);
            model_notice(app, "Choose the deleted items in Trash and select Restore.");
        }
    } else if (job->kind == BULK_RENAME) {
        Job *reverse = job_new(BULK_RENAME, NULL, NULL, SKIP);
        reverse->rename = g_ptr_array_new_with_free_func(rename_free);
        for (guint i = 0; i < job->rename->len; ++i) {
            Rename *r = job->rename->pdata[i];
            char *parent = g_path_get_dirname(r->path);
            char *name = g_filename_from_utf8(r->name, -1, NULL, NULL, NULL);
            char *path = g_build_filename(parent, name, NULL);
            g_ptr_array_add(reverse->rename, rename_new(path, r->source_name));
            g_free(path); g_free(name); g_free(parent);
        }
        job_start(app, reverse);
    }
    job_free(job);
}

void app_reveal(App *app, const char *value, gboolean properties)
{
    char *path = absolute(value, app->location);
    if (!path) return;
    char *parent = g_path_get_dirname(path);
    g_free(app->selection_after);
    if (!g_strcmp0(parent, app->location) && !app->busy) {
        model_select_path(app, path, FALSE);
        app->selection_after = NULL;
    } else {
        app->selection_after = g_strdup(path);
        model_load(app, parent, TRUE);
    }
    if (properties && !app->auto_inspector) app->inspector = TRUE;
    g_free(parent); g_free(path);
    app->dirty = TRUE;
}

gboolean app_show_inspector(const App *app)
{
    if (!app->auto_inspector) return app->inspector;
    if (app->inspector_override >= 0) return app->inspector_override;
    return g_hash_table_size(app->selected) == 1;
}

void app_toggle_auto_inspector(App *app)
{
    app->inspector = app_show_inspector(app);
    app->auto_inspector = !app->auto_inspector;
    app->inspector_override = -1;
    state_write(app, SAVE_AUTO_INSPECTOR, NAME);
    model_notice(app, "Automatic inspector %s", app->auto_inspector ? "on" : "off");
}

void app_set_zoom(App *app, int zoom)
{
    zoom = CLAMP(zoom, 60, 200);
    if (app->zoom == zoom) return;
    app->zoom = zoom;
    app->data_scroll = 0;
    app->dirty = TRUE;
}

void app_action(App *app, Action action)
{
    if (action != ACT_CLOSE_WINDOW) {
        if (app->field != NORMAL && action != ACT_LOCATION && action != ACT_SEARCH)
            end_create(app, TRUE);
        if (action != ACT_RENAME && action != ACT_NEW && action != ACT_SEARCH && action != ACT_LOCATION)
            end_field(app);
    }
    switch (action) {
    case ACT_BACK: model_history(app, -1); break;
    case ACT_FORWARD: model_history(app, 1); break;
    case ACT_UP:
        if (browsing(app) && strcmp(app->location, "/")) {
            char *parent = g_path_get_dirname(app->location);
            model_load(app, parent, TRUE);
            g_free(parent);
        } else if (app->location && !browsing(app)) model_load(app, app->config.home, TRUE);
        break;
    case ACT_HOME: model_load(app, app->config.home, TRUE); break;
    case ACT_REFRESH: model_refresh(app); break;
    case ACT_TERMINAL:
        if (browsing(app)) {
            const char *terminal = app->config.terminal;
            if (!strcmp(terminal, "$TERMINAL")) {
                terminal = g_getenv("TERMINAL");
                if (!terminal || !*terminal) terminal = "st";
            }
            run(app, terminal, app->location, NULL);
        }
        break;
    case ACT_NEW: new_folder(app); break;
    case ACT_LOCATION: {
        char *text = display_name(app->location);
        app_field(app, LOCATION, text, NULL);
        g_free(text);
        break;
    }
    case ACT_SEARCH: app_field(app, SEARCH, app->query, NULL); break;
    case ACT_TRASH:
        if (browsing(app) && app->pick.mode == BROWSE) {
            GPtrArray *selection = model_selection(app);
            if (selection->len) job_start(app, job_new(REMOVE, NULL, selection, SKIP));
            else g_ptr_array_unref(selection);
        } else app_trash_confirm(app, FALSE);
        break;
    case ACT_RENAME:
        if (browsing(app)) {
            Entry *entry = model_single_selection(app);
            if (g_hash_table_size(app->selected) > 1) bulk_start(app);
            else if (entry && !entry->parent) app_field(app, RENAME, entry->label, entry->path);
        }
        break;
    case ACT_COPY: case ACT_CUT: case ACT_COPY_PATH: {
        GPtrArray *selection = model_selection(app);
        if (app->host && (action == ACT_COPY_PATH || browsing(app))) {
            if (!selection->len && action == ACT_COPY_PATH && app->location)
                g_ptr_array_add(selection, g_strdup(app->location));
            if (selection->len) host_copy(app->host, selection, action == ACT_CUT, action == ACT_COPY_PATH);
        }
        g_ptr_array_unref(selection);
        break;
    }
    case ACT_PASTE: if (browsing(app)) host_paste(app->host); break;
    case ACT_HIDDEN:
        app->hidden = !app->hidden;
        model_filter(app); state_write(app, SAVE_HIDDEN, NAME);
        break;
    case ACT_PARENT:
        app->show_parent = !app->show_parent;
        model_filter(app); state_write(app, SAVE_PARENT, NAME);
        break;
    case ACT_DETAILS: case ACT_ICONS: case ACT_COMPACT: case ACT_SEQUENCE: case ACT_TREE:
        if (app->view != (View)(action - ACT_DETAILS)) model_listing_reset(app);
        app->view = action - ACT_DETAILS;
        app->data_scroll = 0;
        model_filter(app);
        state_write(app, SAVE_VIEW, NAME);
        break;
    case ACT_ZOOM_IN: case ACT_ZOOM_OUT: case ACT_ZOOM_RESET:
        app_set_zoom(app, action == ACT_ZOOM_RESET ? app->config.zoom :
                          app->zoom + (action == ACT_ZOOM_IN ? 10 : -10));
        state_write(app, SAVE_ZOOM, NAME);
        break;
    case ACT_INFO:
        if (app->auto_inspector) app->inspector_override = !app_show_inspector(app);
        else {
            app->inspector = !app->inspector;
            state_write(app, SAVE_INSPECTOR, NAME);
        }
        break;
    case ACT_THUMBS: app->thumbs = !app->thumbs; state_write(app, SAVE_THUMBS, NAME); break;
    case ACT_PREVIEW: {
        Entry *entry = model_single_selection(app);
        if (entry && !entry->directory) run(app, app->config.preview, browsing(app) ? app->location : NULL, entry->path);
        break;
    }
    case ACT_SELECT_ALL: model_select_all(app); break;
    case ACT_NEW_WINDOW: {
        const char *path = app->location ? app->location : app->config.home;
        const char *argv[] = {executable, "--new-window", "--config", app->config_path, "--", path, NULL};
        const char *defaults[] = {executable, "--new-window", "--", path, NULL};
        app_spawn(app->config_path ? argv : defaults, NULL, app);
        break;
    }
    case ACT_UNDO: undo(app); break;
    case ACT_CLOSE_WINDOW: app_quit(app, app->pick.mode == BROWSE ? 0 : 1); break;
    case ACT_COUNT: break;
    }
    app->dirty = TRUE;
}
