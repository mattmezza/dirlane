#ifndef DIRLANE_H
#define DIRLANE_H

#include <gio/gio.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define APP_ID "io.github.mattmezza.dirlane"
#define TRASH "trash:///"
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define SEQUENCE_MIN_WIDTH 96
#define SEQUENCE_MAX_WIDTH 2000

typedef enum { DETAILS, ICONS, COMPACT, SEQUENCE, TREE, VIEW_COUNT } View;
typedef enum { NAME, SIZE, TYPE, MODIFIED, CREATED, PERMISSIONS, OWNER, COLUMN_COUNT } Column;
typedef enum { BROWSE, OPEN_FILE, OPEN_FOLDER, SAVE_FILE, EXTRACT_FOLDER } Mode;
typedef enum { NORMAL, LOCATION, SEARCH, RENAME, NEW_FOLDER, FAVORITE_NAME, SAVE_NAME, BULK_EDIT } Field;
typedef enum { COPY, MOVE, REMOVE, RESTORE, EXTRACT, BULK_RENAME, PURGE, ZIP } Operation;
typedef enum {
    SAVE_VIEW, SAVE_SORT, SAVE_HIDDEN, SAVE_PARENT, SAVE_THUMBS, SAVE_ZOOM, SAVE_WIDTH,
    SAVE_SIDEBAR, SAVE_SIDEBAR_WIDTH, SAVE_INSPECTOR_WIDTH, SAVE_INSPECTOR, SAVE_AUTO_INSPECTOR
} StateChange;
typedef enum { SKIP, KEEP_BOTH, REPLACE } Conflict;
typedef enum {
    ACT_BACK, ACT_FORWARD, ACT_UP, ACT_HOME, ACT_REFRESH, ACT_TERMINAL,
    ACT_NEW, ACT_LOCATION, ACT_SEARCH, ACT_TRASH, ACT_RENAME, ACT_COPY, ACT_CUT,
    ACT_PASTE, ACT_COPY_PATH, ACT_HIDDEN, ACT_PARENT, ACT_DETAILS, ACT_ICONS, ACT_COMPACT, ACT_SEQUENCE, ACT_TREE,
    ACT_ZOOM_IN, ACT_ZOOM_OUT, ACT_ZOOM_RESET, ACT_INFO, ACT_PREVIEW, ACT_SELECT_ALL,
    ACT_NEW_WINDOW, ACT_UNDO, ACT_THUMBS, ACT_CLOSE_WINDOW, ACT_COUNT
} Action;
typedef enum { BG, SIDEBAR, SURFACE, TEXT, MUTED, LINE, ACCENT, ON_ACCENT, ERROR_COLOR, COLOR_COUNT } Color;

typedef struct {
    char *font, *mono, *terminal, *preview, *home, *root, *date_format, *size_unit;
    char *colors[COLOR_COUNT], *keys[ACT_COUNT];
    GKeyFile *ini;
    int width, height, radius, sidebar_width, inspector_width, font_size, mono_size;
    int zoom, thumbnail_limit, double_click, drag_hover_ms;
    View view;
    Column columns[COLUMN_COUNT], sort;
    int column_count, widths[COLUMN_COUNT];
    Conflict conflict;
    gboolean descending, dirs_first, hidden, show_parent, thumbnails, inspector, auto_inspector, animate, ask_conflicts;
    gboolean remember_layout, remember_favorites, show_mounts, show_sidebar;
    gboolean home_button, refresh_button, up_button, history_buttons, terminal_button, new_button;
} Settings;

typedef struct {
    char *path, *name, *label, *folded, *collation, *content_type, *type, *owner, *link;
    char *original, *trash_info, *deleted;
    guint64 size;
    guint64 inode;
    guint32 device;
    gint64 modified, created;
    mode_t mode;
    gboolean directory, symlink, hidden, parent;
    int score, depth;
} Entry;

typedef struct {
    const char *path;
    int start, count;
    gboolean loading, failed;
} ListingColumn;

typedef struct {
    char *path, *label, *device;
    int depth;
    gboolean fixed, mount, expanded, can_mount;
} Place;

typedef struct {
    Mode mode;
    gboolean multiple, modal, existing_save;
    char *title, *accept, *name, *parent, *location;
    GVariant *filters, *current_filter, *choices, *files;
    GHashTable *choice_values;
    int filter;
} Pick;

typedef struct {
    char *path, *source_name, *name, *random, *problem, *custom;
} Rename;

typedef enum {
    BULK_NO_RULE = -1, BULK_PREFIX, BULK_SUFFIX, BULK_START, BULK_DIGITS, BULK_RANDOM, BULK_RULE_COUNT
} BulkRule;

typedef struct {
    char prefix[256], suffix[256];
    int start, digits, random;
    gboolean keep_name, keep_ext, before, after;
} BulkRules;

typedef struct {
    char *info;
    guint64 inode;
    guint32 device;
} TrashItem;

typedef struct {
    Operation kind;
    char *target, *origin;
    GPtrArray *paths, *trash_records, *rename, *purge;
    Conflict conflict;
    GCancellable *cancel;
    GMutex lock;
    char *current;
    guint64 bytes, total;
    unsigned done, failed;
    char *error;
} Job;

typedef struct Host Host;
typedef struct Ui Ui;
typedef struct {
    Settings config;
    Pick pick;
    Host *host;
    Ui *ui;
    GMainLoop *loop;
    char *location, *pending_location, *selection_after, *cursor, *anchor;
    char *notice, *query, *field_path, *confirm_path, *config_path;
    GPtrArray *entries, *visible, *favorites, *places, *history, *undo;
    GHashTable *selected, *expanded, *listing_folders;
    GPtrArray *sequence;
    GArray *listing_columns;
    Entry *parent_entry;
    GPtrArray *monitors;
    GVolumeMonitor *volumes;
    GObject *mount_monitor;
    GFileMonitor *state_monitor;
    GCancellable *scan_cancel, *child_cancel;
    unsigned load_serial, listing_serial, scans, children, refresh_source;
    guint64 free_bytes, visible_bytes;
    gint64 notice_until;
    gboolean free_known;
    int history_at, result, data_scroll, side_scroll, inspector_tab;
    View view;
    Column sort;
    gboolean descending, hidden, show_parent, thumbs, inspector, auto_inspector, sidebar, dirty, busy;
    int zoom, column_widths[COLUMN_COUNT], sidebar_width, inspector_width, inspector_override;
    Field field;
    char edit[8192];
    gboolean focus_edit;
    GPtrArray *bulk;
    BulkRules bulk_rules;
    BulkRule bulk_rule;
    int bulk_edit;
    Job *job;
    Job *deferred;
    Job *purge;
    gboolean empty_trash;
    char *state_path;
    GPtrArray *outputs, *reveal_after;
    gboolean portal_result;
    gboolean quitting, close_after_job, creating;
    dev_t new_dev;
    ino_t new_ino;
} App;

extern const char *const view_names[VIEW_COUNT], *const column_names[COLUMN_COUNT];
extern const char *const column_labels[COLUMN_COUNT], *const action_names[ACT_COUNT];
extern const char *const color_names[COLOR_COUNT], *const color_defaults[COLOR_COUNT];
extern const char *executable;

char *absolute(const char *, const char *);
char *app_path(const char *, const char *, const char *);
char *display_name(const char *);
char *format_size(const Settings *, guint64);
char *format_date(const Settings *, gint64);
void settings_init(Settings *, const char *);
void settings_clear(Settings *);
void state_read(App *);
void state_folder(App *);
void state_write(App *, StateChange, Column);
int state_sequence_width(App *, const char *path);
void state_save_sequence_width(App *, const char *path, int width);
void state_favorite(App *, const char *path, const char *label);
gboolean state_remove_favorite(App *, const char *path);
void state_reorder_favorite(App *, const char *path, const char *target, gboolean after);

void model_init(App *);
void model_clear(App *);
void model_load(App *, const char *, gboolean);
void model_refresh(App *);
void model_history(App *, int);
void model_filter(App *);
void model_places(App *);
GPtrArray *model_trashed(GCancellable *);
void model_expand(App *, const char *);
void model_listing_reset(App *);
void model_tree_expand(App *, const char *, gboolean);
gboolean model_tree_expanded(App *, const char *);
void model_sequence_open(App *, const Entry *);
void model_select(App *, int, gboolean, gboolean);
void model_select_path(App *, const char *, gboolean);
void model_select_all(App *);
void model_clear_selection(App *);
void model_move_cursor(App *, int, gboolean);
Entry *model_entry(App *, const char *);
int model_index(App *, const char *);
Entry *model_cursor(App *);
Entry *model_single_selection(App *);
GPtrArray *model_selection(App *);
guint64 model_selected_bytes(App *);
void model_favorite(App *, const char *, const char *);
void model_sort(App *, Column);
void model_notice(App *, const char *, ...) G_GNUC_PRINTF(2, 3);

void app_action(App *, Action);
void app_field(App *, Field, const char *, const char *);
void app_submit(App *);
void app_escape(App *);
void app_open(App *, Entry *, gboolean);
void app_open_with(App *, Entry *, GAppInfo *);
void app_accept(App *);
void app_quit(App *, int);
void app_extract_to(App *);
void app_archive(App *, const char *, GPtrArray *);
void app_zip(App *);
void app_restore(App *, GPtrArray *);
void app_trash_confirm(App *, gboolean);
void app_trash_delete(App *);
void app_set_zoom(App *, int);
void app_toggle_auto_inspector(App *);
gboolean app_show_inspector(const App *);
void app_job_policy(App *, Conflict);
void app_cancel_dialog(App *);
void app_toggle_mount(App *, const char *);
void app_paste_paths(App *, GPtrArray *, gboolean, const char *);
void app_reveal(App *, const char *, gboolean);
void app_spawn(const char *const *, const char *, App *);

Job *job_new(Operation, const char *, GPtrArray *, Conflict);
void job_free(Job *);
void job_start(App *, Job *);
void job_cancel(App *);
void trash_item_free(gpointer);
gboolean file_rename(const char *, const char *, char **, GError **);
gboolean valid_name(const char *);
gboolean archive_supported(const char *);
Rename *rename_new(const char *, const char *);
void rename_free(gpointer);
void bulk_start(App *);
void bulk_set_rule(BulkRules *, BulkRule, const char *);
void bulk_set_name(App *, guint, const char *);
void bulk_rebuild(App *, gboolean);
gboolean bulk_validate(App *);
void bulk_apply(App *);

int host_run(App *, gboolean);
void host_theme(Host *, Settings *);
void host_copy(Host *, const GPtrArray *, gboolean, gboolean);
void host_paste(Host *);
void host_text_paste(Host *);
void host_raise(Host *);
char *host_parent_id(Host *);
void host_drag(Host *, const GPtrArray *, const Entry *, int, int, unsigned);
void host_drag_cancel(Host *);

int portal_serve(gboolean);
gboolean pick_from_variant(Pick *, const char *, char **);
void pick_clear(Pick *);
gboolean pick_match(const Pick *, const Entry *);
void pick_result(App *);
char *pick_folder(Pick *, const char *);
char *command(App *, int, const char *const *, gboolean *);

#endif
