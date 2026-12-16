#include "ui.h"
#include "thumbnail.h"
#include "icons.h"

#include <X11/X.h>
#include <X11/keysym.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>

typedef enum {
    BUTTON, LOCATE, FAVORITE, FAVORITES, PLACE, EXPAND, MOUNT, FILE_ROW, TREE_EXPAND,
    HEADER, RESIZE, RESIZE_PANEL, RESIZE_SEQUENCE, HSCROLL, SCROLL, SEQUENCE_SCROLL, BULK_SCROLL, EDIT, TOGGLE_SIDEBAR, VIEW_MENU,
    INSPECT_TAB, MENU_ITEM, MENU_FILTER, MENU_CHOICE, BUTTON_ACCEPT, BUTTON_CANCEL,
    SAVE_FIELD, BULK_PROP, BULK_ROW, BULK_APPLY, BULK_TOGGLE, JOB_CANCEL,
    CONFLICT, DIALOG_CANCEL, EMPTY_TRASH, DELETE_TRASH, INSPECT_OPEN_WITH, ZOOM_SLIDER
} HitKind;

enum { RENAME_BEFORE, RENAME_AFTER, RENAME_KEEP_EXT, RENAME_KEEP_NAME, RENAME_RANDOMIZE };

typedef struct {
    cui_rect bounds;
    HitKind kind;
    int data;
    const char *tip, *path;
} Hit;

typedef enum {
    MENU_ACTION, MENU_OPEN, MENU_WITH, MENU_APP, MENU_OTHER_APPS, MENU_ADD_FAVORITE,
    MENU_REMOVE_FAVORITE, MENU_RENAME_FAVORITE, MENU_ZIP, MENU_HERE, MENU_EXTRACT_TO, MENU_RESTORE, MENU_UNMOUNT,
    MENU_SORT_BY, MENU_SORT_DIRECTION, MENU_CHOOSE_FILTER, MENU_CHOOSE_CHOICE, MENU_DELETE_TRASH, MENU_AUTO_INSPECTOR
} MenuKind;

typedef struct {
    MenuKind kind;
    char *label, *key, *value;
    GAppInfo *handler;
    int data, icon;
    gboolean active;
} MenuItem;

typedef struct {
    Thumbnail image;
    gboolean pending;
} Cache;

typedef struct {
    Ui *ui;
    char *key, *path;
    gsize limit;
} ThumbTask;

typedef struct {
    char *path;
    int left, width, saved_width, scroll;
} SequenceColumn;

struct Ui {
    App *app;
    Renderer r;
    GArray *hits;
    GArray *sequence_columns;
    GPtrArray *menu;
    GHashTable *thumbs;
    GStringChunk *strings;
    cui_edit *edit;
    char edit_buffer[8192];
    guint64 ids;
    unsigned thumbs_pending, layer;
    int width, height, px, py, mx, my, menu_at, menu_scroll, menu_rows, down_x, down_y;
    int list_x, list_y, list_w, list_h, side_w, inspect_w, row_h, columns, rows_on_page, list_max;
    int content_bottom, zoom_x, zoom_w, bulk_top, bulk_height;
    int tree_max, resize_col, resize_width, resize_x, offset_x, max_x, bulk_y, bulk_max;
    int resize_panel;
    int sequence_reveal, sequence_drag, resize_sequence, resize_sequence_width;
    View layout_view;
    int edit_left, edit_offset;
    float edit_size;
    unsigned long pressed_at;
    gint64 entered_at, menu_open_at;
    gint64 drop_at;
    float menu_alpha;
    char *last_click, *visibility_cursor, *layout_path, *favorite_drag, *down_file;
    char *drop_hover, *spring_path;
    int spring_x, spring_y;
    gboolean pointer_drag, page_drag, horizontal_drag, dragging, closing, draw_all, menu_block, tip_ready;
    gboolean favorite_moved, zoom_drag, edit_drag;
};

static cui_color col(Ui *u, Color c)
{
    return u->r.colors[c];
}

static cui_color mix(cui_color a, cui_color b, float m)
{
    return (cui_color){a.r + (b.r-a.r)*m, a.g + (b.g-a.g)*m, a.b + (b.b-a.b)*m, 255};
}

static cui_rect rect(int x, int y, int w, int h)
{
    return (cui_rect){x, y, MAX(0,w), MAX(0,h)};
}

static gboolean contains(cui_rect b, int x, int y)
{
    return x >= b.x && x < b.x+b.w && y >= b.y && y < b.y+b.h;
}

static int view_icon(View view)
{
    static const int icons[] = {I_LIST_BULLET,I_SQUARES_2X2,I_VIEW_COLUMNS,I_RECTANGLE_GROUP,I_FOLDER_OPEN};
    return icons[view];
}

static cui_id uid(Ui *u)
{
    return ++u->ids;
}

static void box(Ui *u, cui_rect b, cui_box options)
{
    if (u->layer == 2 && u->menu_alpha < 1.0f) {
        options.opacity = u->menu_alpha;
        options.custom_opacity = TRUE;
    }
    if (u->layer)
        cui_begin_portal(u->r.cui, uid(u), options, b, u->layer);
    else
        cui_begin_absolute_box(u->r.cui, uid(u), options, b);
}

static void paint(Ui *u, cui_rect b, cui_color color, int radius)
{
    if (b.w <= 0 || b.h <= 0) return;
    box(u, b, (cui_box){.background = color, .radius = radius});
    cui_end_box(u->r.cui);
}

static void outline(Ui *u, cui_rect b, cui_color background, cui_color border, int radius)
{
    box(u, b, (cui_box){.background = background, .radius = radius, .border = border, .border_width = 1});
    cui_end_box(u->r.cui);
}

static void path_hit(Ui *u, cui_rect bounds, HitKind kind, int data, const char *tip, const char *path)
{
    if (bounds.w < 1 || bounds.h < 1) return;
    Hit region = {bounds, kind, data, tip ? g_string_chunk_insert_const(u->strings, tip) : NULL,
                  path ? g_string_chunk_insert_const(u->strings, path) : NULL};
    g_array_append_val(u->hits, region);
}

static void hit(Ui *u, cui_rect bounds, HitKind kind, int data, const char *tip)
{
    path_hit(u,bounds,kind,data,tip,NULL);
}

static Hit *at(Ui *u, int x, int y)
{
    for (guint i = u->hits->len; i; --i) {
        Hit *h = &g_array_index(u->hits, Hit, i-1);
        if (contains(h->bounds, x, y)) return h;
    }
    return NULL;
}

static void label_flags(Ui *u, cui_rect b, const char *text, float size, cui_color color,
                        gboolean mono, gboolean bold, gboolean center)
{
    if (!text || !*text || b.w < 5 || b.h < 5) return;
    char *valid = g_utf8_validate(text, -1, NULL) ? NULL : g_utf8_make_valid(text, -1);
    char *fitted = renderer_ellipsize(&u->r, valid ? valid : text, size, mono, b.w - 1);
    const char *stable = g_string_chunk_insert(u->strings, fitted);
    g_free(valid);
    g_free(fitted);
    box(u, b, (cui_box){.align_y = CUI_ALIGN_CENTER, .align_x = center ? CUI_ALIGN_CENTER : CUI_ALIGN_START, .clip = TRUE});
    cui_text_line(u->r.cui, cui_string(stable), size, color, size + 4,
                  (cui_text_style){.monospace = mono, .weight = bold ? CUI_TEXT_WEIGHT_BOLD : CUI_TEXT_WEIGHT_NORMAL});
    cui_end_box(u->r.cui);
}

static void label(Ui *u, cui_rect b, const char *text, float size, cui_color color)
{
    label_flags(u, b, text, size, color, FALSE, FALSE, FALSE);
}

static void mono(Ui *u, cui_rect b, const char *text, float size, cui_color color)
{
    label_flags(u, b, text, size, color, TRUE, FALSE, FALSE);
}

static void icon(Ui *u, int x, int y, int size, int which, cui_color color)
{
    box(u, rect(x,y,size,size), (cui_box){0});
    renderer_icon(&u->r, uid(u), which, color, size);
    cui_end_box(u->r.cui);
}

static void centered_icon(Ui *u, cui_rect b, int size, int which, cui_color color)
{
    icon(u, b.x + (b.w-size)/2, b.y + (b.h-size)/2, size, which, color);
}

static void semantic_button(Ui *u, cui_id id, const char *name, gboolean disabled)
{
    cui_interact(u->r.cui, id, CUI_ROLE_BUTTON, cui_string(name), disabled, FALSE, 0);
}

static void icon_button(Ui *u, int x, int y, int which, HitKind kind, int value,
                        const char *tip, gboolean enabled, gboolean active)
{
    cui_rect b = rect(x,y,34,32);
    gboolean hover = contains(b, u->px, u->py) && !u->menu->len && !u->menu_block;
    if (active || hover) paint(u, b, active ? mix(col(u,SURFACE), col(u,ACCENT), .18f) : col(u,SURFACE),
                                u->app->config.radius);
    box(u, b, (cui_box){.align_x = CUI_ALIGN_CENTER, .align_y = CUI_ALIGN_CENTER});
    semantic_button(u, u->ids, tip, !enabled);
    renderer_icon(&u->r, uid(u), which, enabled ? (active ? col(u,ACCENT) : col(u,TEXT)) :
                                                      mix(col(u,BG), col(u,MUTED), .46f), 18);
    cui_end_box(u->r.cui);
    if (enabled) hit(u,b,kind,value,tip);
}

static void text_button(Ui *u, cui_rect b, const char *text, HitKind kind, int value,
                        gboolean highlighted, gboolean enabled)
{
    cui_color bg = highlighted ? col(u,ACCENT) : col(u,SURFACE);
    if (!enabled) bg = mix(bg, col(u,BG), .58f);
    else if (contains(b, u->px, u->py)) bg = mix(bg, col(u,TEXT), .09f);
    box(u, b, (cui_box){.background=bg, .radius=u->app->config.radius, .align_x=CUI_ALIGN_CENTER,
                        .align_y=CUI_ALIGN_CENTER, .clip=TRUE});
    semantic_button(u, u->ids, text, !enabled);
    cui_text_line(u->r.cui, cui_string(text), 13, enabled ? (highlighted ? col(u,ON_ACCENT) : col(u,TEXT)) :
                                                                              col(u,MUTED), 17,
                  (cui_text_style){.weight=CUI_TEXT_WEIGHT_BOLD});
    cui_end_box(u->r.cui);
    if (enabled) hit(u,b,kind,value,NULL);
}

static void edit_sync(Ui *u)
{
    App *a = u->app;
    if (!a->focus_edit) return;
    a->focus_edit = FALSE;
    cui_edit_set_content(u->edit, (cui_edit_content){.text=cui_string(a->edit)});
    size_t len = strlen(a->edit), end = len;
    if (a->field == RENAME || (a->field == BULK_EDIT && a->bulk_edit >= 0)) {
        const char *ext = strrchr(a->edit, '.');
        if (ext && ext != a->edit) end = ext - a->edit;
    }
    cui_edit_select(u->edit, a->field == SEARCH ? end : 0, end);
}

static void edit_display(Ui *u, cui_rect b, float size, const char *placeholder)
{
    if (b.w < 30) return;
    outline(u,b,col(u,SURFACE),col(u,ACCENT),u->app->config.radius);
    edit_sync(u);
    cui_edit_state s = cui_edit_get_state(u->edit);
    int caret=0, height=0, anchor=0, ignored=0;
    const char *text = u->app->edit;
    renderer_text_position(&u->r,text,size,s.cursor,&caret,&height);
    renderer_text_position(&u->r,text,size,s.anchor,&anchor,&ignored);
    int shift = MAX(0, caret - (int)b.w + 22);
    u->edit_left = b.x + 9;
    u->edit_offset = shift;
    u->edit_size = size;
    if (!*text && placeholder) label(u,rect(b.x+10,b.y,b.w-20,b.h),placeholder,size,col(u,MUTED));
    int start = CLAMP(MIN(caret,anchor)-shift+9, 3, (int)b.w-3);
    int end = CLAMP(MAX(caret,anchor)-shift+9, 3, (int)b.w-3);
    if (start != end) paint(u,rect(b.x+start,b.y+6,end-start,b.h-12),mix(col(u,SURFACE),col(u,ACCENT),.30),2);
    box(u, rect(b.x+4,b.y+2,b.w-8,b.h-4), (cui_box){.clip=TRUE, .align_y=CUI_ALIGN_CENTER,
          .offset_x=5-shift});
    const char *stable = g_string_chunk_insert(u->strings,text);
    cui_text_line(u->r.cui,cui_string(stable),size,col(u,TEXT),size+4,(cui_text_style){0});
    cui_end_box(u->r.cui);
    paint(u, rect(b.x+CLAMP(caret-shift+9,3,(int)b.w-3),b.y+6,1,b.h-12), col(u,ACCENT),0);
    hit(u,b,EDIT,0,NULL);
}

static void edit_changed(Ui *u)
{
    App *a = u->app;
    cui_str text = cui_edit_get_text(u->edit);
    if (!strcmp(a->edit,text.data?text.data:"")) return;
    g_strlcpy(a->edit,text.data ? text.data : "",sizeof a->edit);
    if (a->field == SEARCH) {
        g_free(a->query);
        a->query = g_strdup(a->edit);
        a->data_scroll = 0;
        model_filter(a);
    }
    if (a->field == BULK_EDIT) bulk_rebuild(a,FALSE);
    a->dirty = TRUE;
}

static void toolbar(Ui *u)
{
    App *a = u->app;
    paint(u,rect(0,0,u->width,54),col(u,SIDEBAR),0);
    paint(u,rect(0,53,u->width,1),col(u,LINE),0);
    int x = 12, y = 10;
    if (a->config.history_buttons) {
        icon_button(u,x,y,I_CHEVRON_LEFT,BUTTON,ACT_BACK,"Back",a->history_at>0,FALSE); x+=34;
        icon_button(u,x,y,I_CHEVRON_RIGHT,BUTTON,ACT_FORWARD,"Forward",a->history_at+1<(int)a->history->len,FALSE); x+=34;
    }
    if (a->config.up_button) { icon_button(u,x,y,I_ARROW_UP,BUTTON,ACT_UP,"Parent folder",a->location&&strcmp(a->location,"/"),FALSE); x+=34; }
    if (a->config.home_button) { icon_button(u,x,y,I_HOME,BUTTON,ACT_HOME,"Home",TRUE,FALSE); x+=34; }
    if (a->config.refresh_button) { icon_button(u,x,y,I_ARROW_PATH,BUTTON,ACT_REFRESH,"Refresh",TRUE,FALSE); x+=34; }
    x+=5;
    int w = u->width - 14;
    w-=34; icon_button(u,w,y,I_INFORMATION_CIRCLE,BUTTON,ACT_INFO,"Inspector · right-click for automatic mode",TRUE,
                      app_show_inspector(a));
    w-=34; icon_button(u,w,y,view_icon(a->view),
                      VIEW_MENU,0,"View options…",TRUE,FALSE);
    w-=34; icon_button(u,w,y,I_MAGNIFYING_GLASS,BUTTON,ACT_SEARCH,"Search…",TRUE,a->field==SEARCH || (a->query && *a->query));
    if (a->config.terminal_button && u->width > 570) {
        w-=34; icon_button(u,w,y,I_COMMAND_LINE,BUTTON,ACT_TERMINAL,"Open in terminal",a->location&&strcmp(a->location,TRASH),FALSE);
    }
    if (a->config.new_button || a->pick.mode == EXTRACT_FOLDER || a->pick.mode == SAVE_FILE || a->pick.mode == OPEN_FOLDER) {
        w-=34; icon_button(u,w,y,I_FOLDER_PLUS,BUTTON,ACT_NEW,"New folder…",a->location&&strcmp(a->location,TRASH),FALSE);
    }
    if (a->pick.mode==BROWSE && !g_strcmp0(a->location,TRASH)) {
        w-=122;
        text_button(u,rect(w,y,115,32),"Empty Trash…",EMPTY_TRASH,0,FALSE,a->entries->len&&!a->busy&&!a->job);
    }
    w-=7;
    cui_rect b = rect(x,y,w-x,32);
    if (a->field == LOCATION || a->field == SEARCH) {
        edit_display(u,b,a->config.font_size,a->field==SEARCH?"Search this folder…":"Enter a path…");
    } else {
        outline(u,b,col(u,SURFACE),col(u,LINE),a->config.radius);
        int which = a->location && !strcmp(a->location,TRASH) ? I_TRASH : I_FOLDER;
        icon(u,x+10,y+8,16,which,col(u,MUTED));
        char *path = NULL;
        if (a->location && !strcmp(a->location,TRASH)) path=g_strdup("Trash");
        else if (a->location && !strcmp(a->location,g_get_home_dir())) path=g_strdup("~");
        else if (a->location && g_str_has_prefix(a->location,g_get_home_dir()) &&
                 a->location[strlen(g_get_home_dir())] == '/') {
            char *display = display_name(a->location + strlen(g_get_home_dir()));
            path = g_strconcat("~",display,NULL);
            g_free(display);
        } else path=display_name(a->location);
        label(u,rect(x+35,y,w-x-43,32),path,a->config.font_size,col(u,TEXT));
        hit(u,b,LOCATE,0,"Edit location…   Ctrl+L");
        g_free(path);
    }
}

static void heading(Ui *u, int x, int y, int w, const char *text)
{
    label_flags(u,rect(x,y,w,22),text,10,col(u,MUTED),TRUE,TRUE,FALSE);
}

static void sidebar(Ui *u, int top, int bottom)
{
    App *a = u->app;
    int w = u->side_w;
    if (!w) return;
    paint(u,rect(0,top,w,bottom-top),col(u,SIDEBAR),0);
    paint(u,rect(w-1,top,1,bottom-top),col(u,LINE),0);
    int total = 64 + (a->favorites->len + a->places->len)*29 + 78;
    u->tree_max = MAX(0,total-(bottom-top));
    a->side_scroll = CLAMP(a->side_scroll,0,u->tree_max);
    int y=top+11-a->side_scroll;
    if (y>=top) {
        heading(u,16,y,w-34,"FAVORITES");
        icon(u,w-30,y+4,15,I_PLUS,col(u,MUTED));
        hit(u,rect(w-38,y-2,30,26),FAVORITES,1,"Add current folder to favorites");
    }
    y+=26;
    for (guint i=0; i<a->favorites->len; ++i,y+=29) {
        Place *p=a->favorites->pdata[i];
        if (y<top || y+27>bottom) continue;
        cui_rect row=rect(8,y,w-16,27);
        gboolean chosen=!g_strcmp0(a->location,p->path);
        if (chosen || contains(row,u->px,u->py)) paint(u,row,chosen?mix(col(u,SURFACE),col(u,ACCENT),.18f):col(u,SURFACE),a->config.radius);
        int id=!strcmp(p->path,TRASH)?I_TRASH:!strcmp(p->path,a->config.home)?I_HOME:I_STAR;
        icon(u,16,y+5,17,id,col(u,chosen?ACCENT:MUTED));
        label_flags(u,rect(42,y,w-58,27),p->label,13,col(u,chosen?ACCENT:TEXT),FALSE,chosen,FALSE);
        if (u->favorite_moved && contains(row,u->px,u->py) && strcmp(u->favorite_drag,p->path))
            paint(u,rect(12,u->py<y+14?y:y+26,w-24,2),col(u,ACCENT),1);
        path_hit(u,row,FAVORITE,i,p->label,p->path);
    }
    if (!a->favorites->len && y>=top && y+26<bottom) {
        label(u,rect(17,y,w-34,26),"Drop a folder here",12,col(u,MUTED));
        hit(u,rect(8,y,w-16,26),FAVORITES,0,NULL);
        y+=29;
    }
    y+=16;
    if (y>=top && y+22<=bottom) heading(u,16,y,w-32,"FOLDERS");
    y+=26;
    gboolean devices=FALSE;
    for (guint i=0; i<a->places->len; ++i) {
        Place *p=a->places->pdata[i];
        if (p->mount && !devices) {
            y+=16;
            if (y>=top && y+22<=bottom) heading(u,16,y,w-32,"DEVICES");
            y+=26;
            devices=TRUE;
        }
        if (y>=top && y+27<=bottom) {
            cui_rect row=rect(8,y,w-16,27);
            gboolean chosen=p->path&&!g_strcmp0(a->location,p->path);
            if (chosen || contains(row,u->px,u->py))
                paint(u,row,chosen?mix(col(u,SURFACE),col(u,ACCENT),.18f):col(u,SURFACE),a->config.radius);
            if (p->path && !g_strcmp0(p->path,u->drop_hover))
                outline(u,row,mix(col(u,BG),col(u,ACCENT),.24f),col(u,ACCENT),a->config.radius);
            int x=MIN(15+p->depth*13,w/2), tag=0;
            if (!p->mount&&!p->fixed) {
                icon(u,x,y+7,13,p->expanded?I_CHEVRON_DOWN:I_CHEVRON_RIGHT,col(u,MUTED));
                tag=17;
            }
            icon(u,x+tag,y+5,17,p->mount?I_CIRCLE_STACK:p->expanded?I_FOLDER_OPEN:I_FOLDER,col(u,chosen?ACCENT:MUTED));
            int title=x+tag+23;
            label_flags(u,rect(title,y,w-title-12,27),p->label,13,col(u,chosen?ACCENT:TEXT),FALSE,chosen,FALSE);
            hit(u,row,p->mount&&!p->path?MOUNT:PLACE,i,p->label);
            if (tag) hit(u,rect(x-6,y,22,27),EXPAND,i,p->expanded?"Collapse":"Expand");
        }
        y+=29;
    }
}

static int entry_icon(const Entry *e)
{
    if (e->parent) return I_ARROW_UP;
    if (e->directory) return I_FOLDER;
    if (e->symlink) return I_LINK;
    if (g_str_has_prefix(e->content_type,"image/")) return I_PHOTO;
    if (g_str_has_prefix(e->content_type,"audio/")) return I_MUSICAL_NOTE;
    if (g_str_has_prefix(e->content_type,"video/")) return I_FILM;
    if (archive_supported(e->name)) return I_ARCHIVE_BOX;
    if (g_str_has_prefix(e->content_type,"text/")) return I_DOCUMENT_TEXT;
    return I_DOCUMENT;
}

static cui_color icon_color(Ui *u, int id)
{
    switch (id) {
    case I_FOLDER: return col(u,ACCENT);
    case I_PHOTO: case I_FILM: return mix(col(u,MUTED),(cui_color){112,164,234,255},.70);
    case I_MUSICAL_NOTE: return mix(col(u,MUTED),(cui_color){187,141,241,255},.70);
    case I_ARCHIVE_BOX: return mix(col(u,MUTED),(cui_color){217,199,121,255},.72);
    case I_DOCUMENT_TEXT: return mix(col(u,MUTED),(cui_color){155,181,143,255},.68);
    default: return col(u,MUTED);
    }
}

static void cache_free(gpointer data)
{
    Cache *item=data;
    g_free(item->image.pixels);
    g_free(item);
}

static void thumb_free(gpointer data)
{
    Thumbnail *thumb=data;
    g_free(thumb->pixels);
    g_free(thumb);
}

static void thumb_task_free(gpointer data)
{
    ThumbTask *t=data;
    g_free(t->key); g_free(t->path); g_free(t);
}

static void decode(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source; (void)cancel;
    ThumbTask *t=data;
    Thumbnail *th=g_new(Thumbnail,1);
    *th=thumbnail_read(t->path,t->limit);
    g_task_return_pointer(task,th,thumb_free);
}

static void decoded(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    Ui *u=data;
    --u->thumbs_pending;
    if (u->closing) return;
    GTask *task=G_TASK(result);
    ThumbTask *t=g_task_get_task_data(task);
    Cache *item=g_hash_table_lookup(u->thumbs,t->key);
    Thumbnail *thumb=g_task_propagate_pointer(task,NULL);
    if (item && thumb) {
        item->pending=FALSE;
        item->image=*thumb;
        g_free(thumb);
    } else if (thumb) thumb_free(thumb);
    u->app->dirty=TRUE;
}

static Thumbnail *preview(Ui *u, const Entry *e)
{
    if (!g_str_has_prefix(e->content_type,"image/") || e->directory) return NULL;
    char *key=g_strdup_printf("%s\n%" G_GINT64_FORMAT "\n%" G_GUINT64_FORMAT,e->path,e->modified,e->size);
    Cache *item=g_hash_table_lookup(u->thumbs,key);
    if (!item && u->thumbs_pending<6) {
        if (g_hash_table_size(u->thumbs)>180 && !u->thumbs_pending) {
            // Clear at the next frame, after the renderer consumes borrowed pixels.
            u->draw_all=TRUE;
        }
        item=g_new0(Cache,1);
        item->pending=TRUE;
        g_hash_table_insert(u->thumbs,g_strdup(key),item);
        ThumbTask *work=g_new0(ThumbTask,1);
        work->ui=u;
        work->key=g_strdup(key);
        work->path=g_strdup(e->path);
        work->limit=(gsize)u->app->config.thumbnail_limit*1024*1024;
        GTask *task=g_task_new(NULL,NULL,decoded,u);
        g_task_set_task_data(task,work,thumb_task_free);
        ++u->thumbs_pending;
        g_task_run_in_thread(task,decode);
        g_object_unref(task);
    }
    g_free(key);
    return item&&item->image.pixels?&item->image:NULL;
}

static void image_at(Ui *u, Thumbnail *image, cui_rect b)
{
    double scale=MIN(b.w/image->width,b.h/image->height);
    int width=MAX(1,round(scale*image->width)), height=MAX(1,round(scale*image->height));
    box(u,rect(b.x+(b.w-width)/2,b.y+(b.h-height)/2,width,height),(cui_box){0});
    renderer_image(&u->r,uid(u),image->pixels,image->width,image->height,width,height);
    cui_end_box(u->r.cui);
}

static char *cell_value(App *a, const Entry *e, Column c)
{
    if (e->parent && c!=NAME) return g_strdup("");
    switch (c) {
    case NAME: return g_strdup(e->label);
    case SIZE: return e->directory?g_strdup("—"):format_size(&a->config,e->size);
    case TYPE: return g_strdup(e->type);
    case MODIFIED: return format_date(&a->config,e->modified);
    case CREATED: return format_date(&a->config,e->created);
    case PERMISSIONS: return g_strdup_printf("%04o",e->mode&07777);
    case OWNER: return g_strdup(e->owner?e->owner:"—");
    default: return g_strdup("");
    }
}

static int width_of(Ui *u, Column c)
{
    return u->app->column_widths[c];
}

static int listing_column_count(const App *a)
{
    for (int i=0;i<a->config.column_count;++i)
        if (a->config.columns[i]==NAME) return a->config.column_count;
    return a->config.column_count+(a->view==TREE);
}

static Column listing_column(const App *a, int i, int count)
{
    if (count>a->config.column_count) return i ? a->config.columns[i-1] : NAME;
    return a->config.columns[i];
}

static void header(Ui *u, int x, int y, int w)
{
    App *a = u->app;
    int count=listing_column_count(a);
    int nx = x - u->offset_x;
    for (int i = 0; i < count; ++i) {
        Column c = listing_column(a,i,count);
        int width = width_of(u, c);
        int start = MAX(x, nx), end = MIN(nx + width, x + w);
        if (end - start > 5) {
            int labelx = MAX(x, nx + 10);
            gboolean selected = a->sort == c;
            label_flags(u, rect(labelx, y, end - labelx - (selected ? 16 : 5), 32),
                        column_labels[c], 11, col(u, selected ? TEXT : MUTED), FALSE, TRUE, FALSE);
            if (selected && nx + width <= x + w)
                icon(u, nx + width - 18, y + 11, 13, a->descending ? I_ARROW_DOWN : I_ARROW_UP, col(u, ACCENT));
            hit(u, rect(start, y, end - start, 32), HEADER, c, "Sort by this column");
        }
        nx += width;
    }
    nx = x - u->offset_x;
    for (int i = 0; i < count; ++i) {
        Column c = listing_column(a,i,count);
        nx += width_of(u, c);
        if (nx > x + w) break;
        if (nx > x + 4) hit(u, rect(nx - 4, y, 8, 32), RESIZE, c, "Resize column");
    }
    paint(u, rect(x, y + 33, w, 1), col(u, LINE), 0);
}

static void ensure_visible(Ui *u, int capacity)
{
    App *a=u->app;
    if (g_strcmp0(a->cursor,u->visibility_cursor)) {
        g_free(u->visibility_cursor);
        u->visibility_cursor=g_strdup(a->cursor);
        int n=model_index(a,a->cursor);
        if (n>=0) {
            int count=a->view==ICONS?u->columns:1;
            int target=a->view==ICONS?n/count:(a->view==COMPACT?n/u->rows_on_page:n);
            if (a->view==COMPACT) {
                if (target<a->data_scroll) a->data_scroll=target;
                else if (target>=a->data_scroll+u->columns) a->data_scroll=target-u->columns+1;
            } else {
                if (target<a->data_scroll) a->data_scroll=target;
                else if (target>=a->data_scroll+capacity) a->data_scroll=target-capacity+1;
            }
        }
    }
    a->data_scroll=CLAMP(a->data_scroll,0,u->list_max);
}

static void scrollbar(Ui *u, int x, int y, int h, int value, int max, HitKind kind, int fixed, int data)
{
    if (max<=0 || h<25) return;
    int thumb=CLAMP((int)(h*(double)fixed/MAX(1,fixed+max)),23,h);
    int pos=(h-thumb)*(double)value/max;
    paint(u,rect(x+3,y+pos,4,thumb),mix(col(u,LINE),col(u,MUTED),.35),2);
    hit(u,rect(x,y,10,h),kind,data,NULL);
}

static void horizontal_scrollbar(Ui *u, int x, int y, int room)
{
    if (u->max_x<=0 || room<1) return;
    int thumb=MIN(room,MAX(32,(int)(room*(double)room/(room+u->max_x))));
    int pos=(room-thumb)*(double)u->offset_x/u->max_x;
    paint(u,rect(x+pos,y+2,thumb,3),mix(col(u,LINE),col(u,MUTED),.35),2);
    hit(u,rect(x,y,room,9),HSCROLL,0,NULL);
}

static void compact_row(Ui *u, Entry *e, cui_rect b, int start, int end, int glyph, int font)
{
    App *a=u->app;
    int left=MAX((int)b.x,start);
    int fi=entry_icon(e);
    if (start+6>=left && start+6+glyph<=end)
        icon(u,start+6,b.y+(b.h-glyph)/2,glyph,fi,icon_color(u,fi));
    int text=MAX(left,start+14+glyph);
    if ((a->field==RENAME||a->field==NEW_FOLDER) && !g_strcmp0(e->path,a->field_path))
        edit_display(u,rect(text-3,b.y+1,end-text-4,b.h-2),font,NULL);
    else label(u,rect(text,b.y,end-text-8,b.h),e->label,font,col(u,TEXT));
}

static void sequence_column_clear(gpointer data)
{
    SequenceColumn *column=data;
    g_free(column->path);
}

static int sequence_layout(Ui *u, int width)
{
    App *a=u->app;
    int count=a->listing_columns->len;
    int shared=MIN(count,(int)u->sequence_columns->len), i=0;
    for (;i<shared;++i) {
        const ListingColumn *listing=&g_array_index(a->listing_columns,ListingColumn,i);
        const SequenceColumn *column=&g_array_index(u->sequence_columns,SequenceColumn,i);
        if (g_strcmp0(listing->path,column->path)) break;
    }
    if (u->resize_sequence>=i) u->resize_sequence=-1;
    if (u->sequence_drag>=i) u->sequence_drag=-1;
    g_array_set_size(u->sequence_columns,i);
    for (;i<count;++i) {
        const char *path=g_array_index(a->listing_columns,ListingColumn,i).path;
        SequenceColumn column={.path=g_strdup(path),.saved_width=state_sequence_width(a,path)};
        g_array_append_val(u->sequence_columns,column);
    }
    int default_width=MIN(MAX(160,a->zoom*2+34),MAX(160,width));
    int total=0;
    for (i=0;i<count;++i) {
        SequenceColumn *column=&g_array_index(u->sequence_columns,SequenceColumn,i);
        column->left=total;
        int custom_width=i==u->resize_sequence?u->resize_sequence_width:column->saved_width;
        column->width=custom_width?custom_width:default_width;
        total+=column->width;
    }
    return total;
}

static void sequence_listing(Ui *u, int x, int y, int width, int bottom, int font, int glyph)
{
    App *a=u->app;
    int count=a->listing_columns->len;
    u->max_x=MAX(0,sequence_layout(u,width)-width);
    if (u->max_x) bottom-=9;
    int h=MAX(0,bottom-y);
    u->list_x=x; u->list_y=y; u->list_w=width; u->list_h=h;
    u->row_h=MAX(MAX(21,round(a->zoom*.30)),glyph+9);
    u->rows_on_page=MAX(1,h/u->row_h);
    if (u->sequence_reveal>=0 && u->sequence_reveal<count) {
        SequenceColumn c=g_array_index(u->sequence_columns,SequenceColumn,u->sequence_reveal);
        int left=c.left, right=c.left+c.width;
        if (right>u->offset_x+width) u->offset_x=right-width;
        if (left<u->offset_x) u->offset_x=left;
    }
    u->sequence_reveal=-1;
    u->offset_x=CLAMP(u->offset_x,0,u->max_x);
    gboolean cursor_changed=g_strcmp0(a->cursor,u->visibility_cursor)!=0;
    if (cursor_changed) {
        g_free(u->visibility_cursor);
        u->visibility_cursor=g_strdup(a->cursor);
    }
    Entry *cursor=cursor_changed?model_entry(a,a->cursor):NULL;
    int cursor_row=cursor?model_index(a,cursor->path):-1;
    for (int i=0;i<count;++i) {
        ListingColumn c=g_array_index(a->listing_columns,ListingColumn,i);
        SequenceColumn *column=&g_array_index(u->sequence_columns,SequenceColumn,i);
        int *scroll=&column->scroll;
        int max=MAX(0,c.count-u->rows_on_page);
        if (cursor && cursor->depth==i) {
            int row=cursor_row-c.start;
            if (row<*scroll) *scroll=row;
            else if (row>=*scroll+u->rows_on_page) *scroll=row-u->rows_on_page+1;
        }
        *scroll=CLAMP(*scroll,0,max);
        int tx=x+column->left-u->offset_x, edge=tx+column->width;
        int start=MAX(x,tx), end=MIN(x+width,edge);
        if (start>=end) continue;
        int track=edge-18;
        path_hit(u,rect(start,y,end-start,h),SEQUENCE_SCROLL,i,NULL,c.path);
        int right=MIN(end,track);
        for (int line=0;line<u->rows_on_page && *scroll+line<c.count;++line) {
            int n=c.start+*scroll+line;
            Entry *e=a->visible->pdata[n];
            int ty=y+line*u->row_h;
            if (ty+u->row_h>bottom) break;
            cui_rect b=rect(MAX(start,tx+3),ty+2,right-MAX(start,tx+3),u->row_h-4);
            gboolean selected=g_hash_table_contains(a->selected,e->path);
            gboolean branch=i+1<count && !g_strcmp0(e->path,a->sequence->pdata[i]);
            gboolean hover=contains(b,u->px,u->py) && !u->menu->len && !u->menu_block;
            if (selected||branch||hover)
                paint(u,b,selected?mix(col(u,BG),col(u,ACCENT),.20f):col(u,SURFACE),a->config.radius);
            if (!g_strcmp0(e->path,u->drop_hover))
                outline(u,b,mix(col(u,BG),col(u,ACCENT),.24f),col(u,ACCENT),a->config.radius);
            path_hit(u,b,FILE_ROW,n,e->label,e->path);
            int arrow=e->directory&&!e->parent?19:0;
            if (b.w>0 && right-arrow>start) compact_row(u,e,b,tx+3,right-arrow,glyph,font);
            if (arrow && track-17>=start && track-4<=end)
                icon(u,track-17,ty+(u->row_h-13)/2,13,I_CHEVRON_RIGHT,col(u,selected||branch?ACCENT:MUTED));
        }
        if (!c.count)
            label_flags(u,rect(start+6,y+12,end-start-12,26),
                        c.loading?"Reading folder…":c.failed?"Cannot read folder":
                        a->query&&*a->query?"No matching files":"This folder is empty",
                        font,col(u,MUTED),FALSE,FALSE,TRUE);
        if (track>=start && track+10<=end)
            scrollbar(u,track,y,h,*scroll,max,SEQUENCE_SCROLL,u->rows_on_page,i+1);
        if (edge<=x+width) {
            cui_rect handle=rect(MAX(start,edge-8),y,MIN(8,end-start),h);
            gboolean active=u->resize_sequence==i ||
                            (contains(handle,u->px,u->py) && !u->menu->len && !u->menu_block);
            paint(u,rect(edge-(active?2:1),y,active?2:1,h),col(u,active?ACCENT:LINE),0);
            hit(u,handle,RESIZE_SEQUENCE,i,"Resize column");
        }
    }
    horizontal_scrollbar(u,x,bottom,width);
}

static void listing(Ui *u, int x, int y, int width, int bottom)
{
    App *a=u->app;
    int itemfont=round(a->config.font_size*a->zoom/100.0);
    int numfont=round(a->config.mono_size*a->zoom/100.0);
    int glyph_size=MAX(14,(int)round(itemfont*1.22));
    if (a->view==SEQUENCE) {
        sequence_listing(u,x,y,width,bottom,itemfont,glyph_size);
        return;
    }
    int caption=MAX(27,itemfont+9);
    int room=MAX(1,width-9);
    gboolean tree=a->view==TREE, details=a->view==DETAILS||tree, compact=a->view==COMPACT;
    int fields=details?listing_column_count(a):0;
    int colw=compact?MAX(175,a->zoom*2+39):MAX(86,a->zoom+22);
    u->max_x=0;
    if (details) {
        int sum=0;
        for (int i=0;i<fields;++i) sum+=width_of(u,listing_column(a,i,fields));
        u->max_x=MAX(0,sum-room);
        u->offset_x=CLAMP(u->offset_x,0,u->max_x);
        header(u,x,y,room);
        y+=34;
        if (u->max_x>0) bottom-=9;
    }
    int h=MAX(0,bottom-y);
    u->list_x=x; u->list_y=y; u->list_h=h; u->list_w=width;
    u->row_h=compact||details?MAX(MAX(21,round(a->zoom*.30)),glyph_size+9):
                              MAX(MAX(76,a->zoom+15),caption+45);
    int old_rows=u->rows_on_page,old_columns=u->columns;
    u->rows_on_page=MAX(1,h/u->row_h);
    u->columns=details?1:MAX(1,room/colw);
    if (old_rows!=u->rows_on_page||old_columns!=u->columns) g_clear_pointer(&u->visibility_cursor,g_free);
    if (!details) colw=room/u->columns;
    int count=(int)a->visible->len;
    int units=details?count:compact?(count+u->rows_on_page-1)/u->rows_on_page:(count+u->columns-1)/u->columns;
    u->list_max=MAX(0,units-(compact?u->columns:u->rows_on_page));
    ensure_visible(u,u->rows_on_page);
    for (int coln=0;coln<u->columns;++coln) {
        for (int line=0;line<u->rows_on_page;++line) {
            int n=details?(a->data_scroll+line):compact?
                  ((a->data_scroll+coln)*u->rows_on_page+line):((a->data_scroll+line)*u->columns+coln);
            if (n>=count) break;
            const int tx=x+coln*colw, ty=y+line*u->row_h;
            Entry *e=a->visible->pdata[n];
            cui_rect b=rect(tx+3,ty+(details?0:2),colw-5,u->row_h-(details?0:4));
            if (details) b=rect(tx,ty,room,u->row_h);
            gboolean selected=g_hash_table_contains(a->selected,e->path);
            gboolean hover=contains(b,u->px,u->py) && !u->menu->len && !u->menu_block;
            if (selected || hover || (details && n%2==1)) {
                cui_color bg=selected?mix(col(u,BG),col(u,ACCENT),.20f):
                              hover?col(u,SURFACE):mix(col(u,BG),col(u,TEXT),.025f);
                paint(u,b,bg,details?0:a->config.radius);
            }
            if (selected && details) paint(u,rect(tx,ty,2,b.h),col(u,ACCENT),0);
            if (!g_strcmp0(e->path,u->drop_hover))
                outline(u,b,mix(col(u,BG),col(u,ACCENT),.24f),col(u,ACCENT),details?0:a->config.radius);
            gboolean inline_edit=(a->field==RENAME || a->field==NEW_FOLDER) && !g_strcmp0(e->path,a->field_path);
            int fi=entry_icon(e);
            path_hit(u,b,FILE_ROW,n,e->label,e->path);
            if (details) {
                int nx=tx-u->offset_x;
                for (int i=0;i<fields;++i) {
                    Column c=listing_column(a,i,fields);
                    int tw=width_of(u,c), sx=nx, ex=MIN(nx+tw,tx+room);
                    int left=MAX(sx,tx);
                    if (ex-left>7) {
                        gboolean numeric=c==SIZE||c==MODIFIED||c==CREATED||c==PERMISSIONS;
                        int is=MIN(glyph_size,tw-16);
                        int name_x=sx+10;
                        if (c==NAME&&tree) {
                            int indent=MIN(e->depth*16,MAX(0,tw-is-66));
                            int branch=name_x+indent;
                            if (e->directory&&!e->parent&&branch>=tx&&branch+15<=ex) {
                                gboolean open=model_tree_expanded(a,e->path);
                                icon(u,branch,ty+(b.h-13)/2,13,open?I_CHEVRON_DOWN:I_CHEVRON_RIGHT,col(u,MUTED));
                                path_hit(u,rect(branch-4,ty,21,b.h),TREE_EXPAND,n,open?"Collapse":"Expand",e->path);
                                if (open) fi=I_FOLDER_OPEN;
                            }
                            name_x=branch+18;
                        }
                        if (c==NAME&&name_x>=tx&&name_x+is<=ex) {
                            icon(u,name_x,ty+(b.h-is)/2,is,fi,icon_color(u,fi));
                        }
                        int start=MAX(tx+1,c==NAME?name_x+8+is:nx+10);
                        cui_rect cell=rect(start,ty,ex-start-8,b.h);
                        if (c==NAME&&inline_edit) edit_display(u,rect(start-3,ty+2,ex-start-3,b.h-4),itemfont,NULL);
                        else {
                            char *v=cell_value(a,e,c);
                            label_flags(u,cell,v,numeric?numfont:itemfont,col(u,c==NAME||selected?TEXT:MUTED),
                                        numeric,FALSE,FALSE);
                            g_free(v);
                        }
                    }
                    nx+=tw;
                }
            } else if (compact) {
                compact_row(u,e,b,tx+3,tx+colw,glyph_size,itemfont);
            } else {
                int image_height=MAX(25,(int)b.h-caption-9);
                int glyph=MIN(image_height,CLAMP(a->zoom*49/100,30,98));
                Thumbnail *thumb=a->thumbs?preview(u,e):NULL;
                if (thumb) image_at(u,thumb,rect(tx+7,ty+6,colw-14,image_height));
                else centered_icon(u,rect(tx,ty+3,colw,image_height),glyph,fi,icon_color(u,fi));
                if (inline_edit) edit_display(u,rect(tx+7,ty+b.h-caption,colw-14,caption),itemfont,NULL);
                else label_flags(u,rect(tx+6,ty+b.h-caption-2,colw-12,caption),e->label,itemfont,col(u,TEXT),FALSE,FALSE,TRUE);
            }
        }
    }
    if (!count) {
        cui_rect area=rect(x,y,room,h);
        centered_icon(u,rect(x,y+h/3,room,48),36,a->busy?I_ARROW_PATH:a->query&&*a->query?I_MAGNIFYING_GLASS:I_FOLDER_OPEN,col(u,MUTED));
        label_flags(u,rect(area.x,y+h/3+53,area.w,26),
                    a->busy?"Reading folder…":a->query&&*a->query?"No matching files":"This folder is empty",
                    15,col(u,TEXT),FALSE,TRUE,TRUE);
    }
    scrollbar(u,x+width-10,y,h,a->data_scroll,u->list_max,SCROLL,compact?u->columns:u->rows_on_page,0);
    if (details) horizontal_scrollbar(u,x,bottom,room);
}

static void inspector(Ui *u, int x, int y, int w, int bottom)
{
    App *a=u->app;
    if (!w) return;
    paint(u,rect(x,y,w,bottom-y),col(u,SIDEBAR),0);
    paint(u,rect(x,y,1,bottom-y),col(u,LINE),0);
    text_button(u,rect(x+13,y+12,(w-33)/2,30),"Details",INSPECT_TAB,0,a->inspector_tab==0,TRUE);
    text_button(u,rect(x+20+(w-33)/2,y+12,(w-33)/2,30),"Preview",INSPECT_TAB,1,a->inspector_tab==1,TRUE);
    Entry *e=model_single_selection(a);
    if (!e) {
        label_flags(u,rect(x+8,y+60,w-16,28),
                    g_hash_table_size(a->selected)>1?"Select a single item":"Select an item",
                    13,col(u,MUTED),FALSE,FALSE,TRUE);
        return;
    }
    y+=62;
    Thumbnail *thumb=a->inspector_tab==1?preview(u,e):NULL;
    int image_height=CLAMP(bottom-y-120,30,w);
    if (thumb) image_at(u,thumb,rect(x+12,y,w-24,image_height));
    else {
        int id=entry_icon(e);
        centered_icon(u,rect(x,y,w,48),38,id,icon_color(u,id));
    }
    y+=thumb?image_height+8:50;
    label_flags(u,rect(x+12,y,w-24,30),e->label,15,col(u,TEXT),FALSE,TRUE,TRUE);
    y+=37;
    if (a->inspector_tab==1) {
        if (!e->directory) {
            text_button(u,rect(x+14,y,w-28,31),"Open in View",BUTTON,ACT_PREVIEW,TRUE,TRUE);
            text_button(u,rect(x+14,y+38,w-28,31),"Open in…",INSPECT_OPEN_WITH,0,FALSE,TRUE);
        }
        return;
    }
    for (int c=SIZE;c<COLUMN_COUNT&&y+45<bottom;++c) {
        heading(u,x+15,y,w-30,column_labels[c]);
        char *v=cell_value(a,e,c);
        if (c==TYPE||c==OWNER) label(u,rect(x+15,y+19,w-30,22),v,13,col(u,TEXT));
        else mono(u,rect(x+15,y+19,w-30,22),v,12,col(u,TEXT));
        y+=43;
        g_free(v);
    }
    const char *const labels[]={"Path","MIME type","Link target","Original location","Deleted"};
    const char *values[]={e->path,e->content_type,e->link,e->original,e->deleted};
    for (guint i=0;i<ARRAY_SIZE(values)&&y+44<bottom;++i) {
        if (!values[i]) continue;
        heading(u,x+15,y,w-30,labels[i]);
        label(u,rect(x+15,y+19,w-30,22),values[i],12,col(u,TEXT));
        y+=43;
    }
}

static int bottom_bar(Ui *u)
{
    App *a=u->app;
    int bottom=u->height;
    if (a->pick.mode!=BROWSE) {
        int v=a->pick.mode==SAVE_FILE?52:46;
        if ((a->pick.choices && g_variant_n_children(a->pick.choices)) ||
            (a->pick.mode == SAVE_FILE && a->pick.filters && g_variant_n_children(a->pick.filters))) v+=40;
        bottom-=v;
        paint(u,rect(0,bottom,u->width,v),col(u,SIDEBAR),0);
        paint(u,rect(0,bottom,u->width,1),col(u,LINE),0);
        int cy=u->height-39, x=u->width-233;
        text_button(u,rect(x,cy,96,31),"Cancel",BUTTON_CANCEL,0,FALSE,TRUE);
        text_button(u,rect(x+104,cy,118,31),a->pick.accept?a->pick.accept:"Open",BUTTON_ACCEPT,0,TRUE,!a->busy);
        if (a->pick.mode==SAVE_FILE) {
            cui_rect field=rect(15,cy,x-28,31);
            if (a->field==SAVE_NAME) edit_display(u,field,a->config.font_size,"File name");
            else {
                outline(u,field,col(u,SURFACE),col(u,LINE),a->config.radius);
                label(u,rect(26,cy,field.w-18,31),a->pick.name&&*a->pick.name?a->pick.name:"File name",
                      13,col(u,a->pick.name&&*a->pick.name?TEXT:MUTED));
                hit(u,field,SAVE_FIELD,0,NULL);
            }
        } else if (a->pick.filters&&g_variant_n_children(a->pick.filters)) {
            GVariant *filter=g_variant_get_child_value(a->pick.filters,a->pick.filter);
            const char *name=NULL;
            g_variant_get_child(filter,0,"&s",&name);
            text_button(u,rect(15,cy,MIN(200,x-24),31),g_string_chunk_insert(u->strings,name),MENU_FILTER,0,FALSE,TRUE);
            g_variant_unref(filter);
        }
        if (a->pick.mode==SAVE_FILE && a->pick.filters && g_variant_n_children(a->pick.filters)) {
            // The picker filter list fits in the expanded row while the filename remains visible.
            GVariant *filter=g_variant_get_child_value(a->pick.filters,a->pick.filter);
            const char *name;
            g_variant_get_child(filter,0,"&s",&name);
            text_button(u,rect(15,bottom+5,MIN(180,x-26),27),g_string_chunk_insert(u->strings,name),MENU_FILTER,0,FALSE,TRUE);
            g_variant_unref(filter);
        }
        if (a->pick.choices) {
            gsize count=g_variant_n_children(a->pick.choices);
            int right=u->width-16;
            for (gsize i=0;i<count&&right>154;++i) {
                GVariant *choice=g_variant_get_child_value(a->pick.choices,i);
                const char *name,*key;
                g_variant_get_child(choice,0,"&s",&key);
                g_variant_get_child(choice,1,"&s",&name);
                const char *current=g_hash_table_lookup(a->pick.choice_values,key);
                char *shown=g_strdup_printf("%s · %s",name,current?current:"");
                int w=CLAMP((int)renderer_measure(&u->r,shown,13,FALSE)+24,100,196);
                right-=w+6;
                text_button(u,rect(right,bottom+5,w,27),g_string_chunk_insert(u->strings,shown),MENU_CHOICE,i,FALSE,TRUE);
                g_free(shown);
                g_variant_unref(choice);
            }
        }
    }
    bottom-=32;
    paint(u,rect(0,bottom,u->width,32),col(u,SIDEBAR),0);
    paint(u,rect(0,bottom,u->width,1),col(u,LINE),0);
    icon(u,11,bottom+8,17,I_BARS_3_BOTTOM_LEFT,col(u,MUTED));
    hit(u,rect(4,bottom+2,30,28),TOGGLE_SIDEBAR,0,"Show or hide sidebar");
    char zoom_label[16];
    g_snprintf(zoom_label,sizeof zoom_label,"%d%%",a->zoom);
    int reset=u->width-59;
    text_button(u,rect(reset,bottom+4,49,24),g_string_chunk_insert(u->strings,zoom_label),
                BUTTON,ACT_ZOOM_RESET,FALSE,TRUE);
    hit(u,rect(reset,bottom+4,49,24),BUTTON,ACT_ZOOM_RESET,"Reset zoom");
    u->zoom_w=u->width>=630?106:77;
    u->zoom_x=reset-u->zoom_w-13;
    int center=bottom+16;
    int thumb=u->zoom_x+(a->zoom-60)*u->zoom_w/140;
    paint(u,rect(u->zoom_x,center-2,u->zoom_w,4),col(u,LINE),2);
    paint(u,rect(u->zoom_x,center-2,thumb-u->zoom_x,4),col(u,ACCENT),2);
    paint(u,rect(thumb-5,center-5,10,10),col(u,ACCENT),5);
    cui_rect slider=rect(u->zoom_x-7,bottom+3,u->zoom_w+14,26);
    box(u,slider,(cui_box){0});
    cui_interact(u->r.cui,u->ids,CUI_ROLE_SLIDER,cui_string("Zoom"),FALSE,FALSE,0);
    cui_end_box(u->r.cui);
    hit(u,slider,ZOOM_SLIDER,0,"Zoom");

    guint selected=g_hash_table_size(a->selected);
    char *size=format_size(&a->config,selected?model_selected_bytes(a):a->visible_bytes);
    char *space=a->free_known?format_size(&a->config,a->free_bytes):NULL;
    char *summary=selected?g_strdup_printf("%u selected  ·  %s",selected,size):
        g_strdup_printf("%u %s  ·  %s",a->visible->len,a->visible->len==1?"item":"items",size);
    char *free_space=space?g_strdup_printf("%s free",space):g_strdup("Free space unavailable");
    int status_width=u->zoom_x-60;
    int free_width=MIN((int)renderer_measure(&u->r,free_space,11,TRUE)+3,status_width/2);
    mono(u,rect(40,bottom,status_width-free_width-8,32),summary,11,col(u,selected?ACCENT:MUTED));
    mono(u,rect(40+status_width-free_width,bottom,free_width,32),free_space,11,col(u,MUTED));
    g_free(size); g_free(space); g_free(summary); g_free(free_space);
    return bottom;
}

static void operation_notice(Ui *u, int bottom)
{
    App *a=u->app;
    if (!a->job && (!a->notice || !a->notice_until)) return;
    int x=12,y=bottom-44;
    int w=MIN(u->width-24,680);
    u->layer=1;
    if (a->job) {
        Job *job=a->job;
        g_mutex_lock(&job->lock);
        unsigned total=job->kind==BULK_RENAME||job->kind==ZIP?1:job->paths->len;
        unsigned done=job->done+job->failed;
        char *amount=format_size(&a->config,job->bytes);
        char *note=g_strdup_printf("%u / %u  ·  %s  ·  %s",done,total,amount,job->current?job->current:"Preparing…");
        g_mutex_unlock(&job->lock);
        outline(u,rect(x,y,w,36),col(u,SIDEBAR),col(u,LINE),a->config.radius);
        paint(u,rect(x+12,y+14,64,8),col(u,LINE),3);
        paint(u,rect(x+12,y+14,total?64*done/total:0,8),col(u,ACCENT),3);
        mono(u,rect(x+87,y,w-176,36),note,11,col(u,TEXT));
        text_button(u,rect(x+w-77,y+5,69,26),"Cancel",JOB_CANCEL,0,FALSE,TRUE);
        g_free(amount); g_free(note);
    } else {
        w=MIN(w,(int)renderer_measure(&u->r,a->notice,12,FALSE)+30);
        outline(u,rect(x,y,w,36),col(u,SIDEBAR),col(u,LINE),a->config.radius);
        label(u,rect(x+13,y,w-26,36),a->notice,12,col(u,ACCENT));
    }
    u->layer=0;
}

static void bulk_modal(Ui *u)
{
    App *a=u->app;
    int modal_w=MIN(1000,u->width-28);
    int modal_h=MIN(MIN(660,u->height-26),MAX(400,246+(int)MIN(a->bulk->len,20)*30));
    int left=(u->width-modal_w)/2, top=(u->height-modal_h)/2;
    int x=left+18,w=modal_w-36,bottom=top+modal_h;
    u->layer=3;
    g_array_set_size(u->hits,0);
    paint(u,rect(0,0,u->width,u->height),(cui_color){5,3,4,145},0);
    outline(u,rect(left,top,modal_w,modal_h),col(u,SIDEBAR),col(u,LINE),a->config.radius+3);
    char *title=g_strdup_printf("Rename %u items",a->bulk->len);
    label_flags(u,rect(x,top+10,w,31),title,20,col(u,TEXT),FALSE,TRUE,FALSE);
    g_free(title);
    const BulkRules *rules=&a->bulk_rules;
    const char *names[]={"Prefix","Suffix","Start at","Digits","Random length"};
    char *values[]={a->bulk_rules.prefix,a->bulk_rules.suffix,g_strdup_printf("%d",rules->start),
                    g_strdup_printf("%d",rules->digits),g_strdup_printf("%d",rules->random)};
    int each=(w-32)/BULK_RULE_COUNT;
    for (BulkRule i=BULK_PREFIX;i<BULK_RULE_COUNT;++i) {
        int left=x+i*(each+8);
        heading(u,left,top+50,each,names[i]);
        cui_rect b=rect(left,top+73,each,30);
        if (a->field==BULK_EDIT&&a->bulk_rule==i) edit_display(u,b,13,NULL);
        else {
            outline(u,b,col(u,SURFACE),col(u,LINE),a->config.radius);
            label(u,rect(left+9,top+73,each-18,30),*values[i]?values[i]:"—",13,col(u,TEXT));
            hit(u,b,BULK_PROP,i,NULL);
        }
    }
    for (int i=BULK_START;i<BULK_RULE_COUNT;++i) g_free(values[i]);
    text_button(u,rect(x,top+114,50,28),"Before",BULK_TOGGLE,RENAME_BEFORE,rules->before,TRUE);
    text_button(u,rect(x+56,top+114,46,28),"After",BULK_TOGGLE,RENAME_AFTER,rules->after,TRUE);
    text_button(u,rect(x+108,top+114,103,28),"Keep extension",BULK_TOGGLE,RENAME_KEEP_EXT,rules->keep_ext,TRUE);
    text_button(u,rect(x+217,top+114,86,28),"Keep name",BULK_TOGGLE,RENAME_KEEP_NAME,rules->keep_name,TRUE);
    int random=rules->random;
    if (a->field==BULK_EDIT && a->bulk_rule==BULK_RANDOM)
        random=g_ascii_strtoll(a->edit,NULL,10)>0;
    text_button(u,rect(x+309,top+114,79,28),"Randomize",BULK_TOGGLE,RENAME_RANDOMIZE,FALSE,random>0);
    int y=top+158;
    heading(u,x+8,y,w/2,"ORIGINAL");
    heading(u,x+8+w/2,y,w/2,"NEW NAME");
    y+=27;
    u->bulk_top=y;
    u->bulk_height=MAX(0,bottom-y-56);
    int rows=u->bulk_height/30;
    u->bulk_max=MAX(0,(int)a->bulk->len-rows);
    u->bulk_y=CLAMP(u->bulk_y,0,u->bulk_max);
    for (int i=u->bulk_y;i<(int)a->bulk->len&&i<u->bulk_y+rows;++i,y+=30) {
        Rename *r=a->bulk->pdata[i];
        if (i%2==0) paint(u,rect(x,y,w,29),col(u,SURFACE),a->config.radius);
        label(u,rect(x+8,y,w/2-13,29),r->source_name,13,col(u,MUTED));
        cui_rect b=rect(x+w/2,y,w/2-14,29);
        int warning=r->problem?MIN(100,w/4):0;
        if (a->field==BULK_EDIT&&a->bulk_edit==i) edit_display(u,rect(b.x,b.y,b.w-warning,b.h),13,NULL);
        else {
            label(u,rect(b.x+8,y,b.w-warning-12,29),r->name,13,col(u,r->problem?ERROR_COLOR:TEXT));
            hit(u,b,BULK_ROW,i,"Edit planned name…");
        }
        if (warning) label(u,rect(b.x+b.w-warning+4,y,warning-4,29),r->problem,11,col(u,ERROR_COLOR));
    }
    scrollbar(u,x+w-9,u->bulk_top,u->bulk_height,u->bulk_y,u->bulk_max,BULK_SCROLL,rows,0);
    gboolean ready=TRUE;
    for (guint i=0;i<a->bulk->len;++i) {
        Rename *r=a->bulk->pdata[i];
        if (r->problem) ready=FALSE;
    }
    text_button(u,rect(x+w-213,bottom-47,100,32),"Cancel",DIALOG_CANCEL,1,FALSE,TRUE);
    text_button(u,rect(x+w-104,bottom-47,104,32),"Rename",BULK_APPLY,0,TRUE,ready);
    u->layer=0;
}

static void menu_free(gpointer data)
{
    MenuItem *item=data;
    g_free(item->label); g_free(item->key); g_free(item->value);
    g_clear_object(&item->handler);
    g_free(item);
}

static MenuItem *menu_add(Ui *u, MenuKind kind, const char *text, int glyph, int data, gboolean active)
{
    MenuItem *item=g_new0(MenuItem,1);
    item->label=g_strdup(text);
    item->kind=kind; item->icon=glyph; item->data=data; item->active=active;
    g_ptr_array_add(u->menu,item);
    return item;
}

static void menu_begin(Ui *u, int x, int y)
{
    g_ptr_array_set_size(u->menu,0);
    u->mx=x; u->my=y;
    u->menu_at=-1;
    u->menu_scroll=0;
    u->menu_open_at=g_get_monotonic_time();
    u->app->dirty=TRUE;
}

static void view_menu(Ui *u, int x, int y)
{
    App *a=u->app;
    menu_begin(u,x,y);
    menu_add(u,MENU_ACTION,"Details",I_LIST_BULLET,ACT_DETAILS,a->view==DETAILS);
    menu_add(u,MENU_ACTION,"Icons",I_SQUARES_2X2,ACT_ICONS,a->view==ICONS);
    menu_add(u,MENU_ACTION,"Compact",I_VIEW_COLUMNS,ACT_COMPACT,a->view==COMPACT);
    menu_add(u,MENU_ACTION,"Sequence",view_icon(SEQUENCE),ACT_SEQUENCE,a->view==SEQUENCE);
    menu_add(u,MENU_ACTION,"Tree",view_icon(TREE),ACT_TREE,a->view==TREE);
    menu_add(u,MENU_ACTION,"Show hidden files",I_EYE,ACT_HIDDEN,a->hidden);
    menu_add(u,MENU_ACTION,"Show parent folder",I_ARROW_UP,ACT_PARENT,a->show_parent);
    menu_add(u,MENU_ACTION,"Show thumbnails",I_PHOTO,ACT_THUMBS,a->thumbs);
    menu_add(u,MENU_SORT_BY,"Sort by…",I_BARS_ARROW_DOWN,-1,FALSE);
    menu_add(u,MENU_AUTO_INSPECTOR,"Automatic inspector",I_INFORMATION_CIRCLE,0,a->auto_inspector);
    if (a->pick.mode==BROWSE) menu_add(u,MENU_ACTION,"New window",I_WINDOW,ACT_NEW_WINDOW,FALSE);
}

static gboolean in_listing(Ui *u, int x, int y)
{
    return x>=u->side_w && x<u->width-u->inspect_w && y>=54 && y<u->content_bottom;
}

static gboolean selection_is_archives(App *a)
{
    guint remaining=g_hash_table_size(a->selected);
    if (!remaining) return FALSE;
    for (guint i=0;remaining&&i<a->visible->len;++i) {
        Entry *e=a->visible->pdata[i];
        if (!g_hash_table_contains(a->selected,e->path)) continue;
        if (e->directory||!archive_supported(e->name)) return FALSE;
        --remaining;
    }
    return !remaining;
}

static void listing_open_entry(Ui *, Entry *);

static void sort_menu(Ui *u)
{
    App *a=u->app;
    static const int icons[COLUMN_COUNT] = {
        [NAME]=I_TAG, [SIZE]=I_SCALE, [TYPE]=I_DOCUMENT, [MODIFIED]=I_CLOCK,
        [CREATED]=I_CALENDAR, [PERMISSIONS]=I_LOCK_CLOSED, [OWNER]=I_USER
    };
    for (int c=0;c<COLUMN_COUNT;++c) menu_add(u,MENU_SORT_BY,column_labels[c],icons[c],c,(int)a->sort==c);
    menu_add(u,MENU_SORT_DIRECTION,"Descending",I_ARROW_DOWN,0,a->descending);
}

static void context(Ui *u, Hit *item, int x, int y)
{
    App *a=u->app;
    menu_begin(u,x,y);
    if (item && item->kind==BUTTON && item->data==ACT_INFO) {
        app_toggle_auto_inspector(a);
    } else if (item && item->kind==FAVORITE) {
        menu_add(u,MENU_RENAME_FAVORITE,"Rename favorite…",I_PENCIL_SQUARE,0,FALSE)->key=g_strdup(item->path);
        if (strcmp(item->path,TRASH))
            menu_add(u,MENU_REMOVE_FAVORITE,"Remove favorite",I_MINUS_CIRCLE,0,FALSE)->key=g_strdup(item->path);
    } else if (item&&(item->kind==PLACE||item->kind==MOUNT||item->kind==EXPAND)) {
        Place *p=a->places->pdata[item->data];
        if (p->path) menu_add(u,MENU_ADD_FAVORITE,"Add to favorites",I_STAR,item->data,FALSE);
        if (p->mount&&p->device)
            menu_add(u,MENU_UNMOUNT,p->path?"Unmount":"Mount",p->path?I_ARROW_UP_TRAY:I_ARROW_DOWN_TRAY,item->data,FALSE);
    } else if (item&&(item->kind==FILE_ROW||item->kind==TREE_EXPAND)) {
        int row=model_index(a,item->path);
        if (row<0) return;
        Entry *e=a->visible->pdata[row];
        if (!g_hash_table_contains(a->selected,e->path)) model_select(a,row,FALSE,FALSE);
        if (e->parent) {
            menu_add(u,MENU_OPEN,"Open parent folder",I_ARROW_UP,0,FALSE);
            return;
        }
        gboolean single=g_hash_table_size(a->selected)==1;
        if (!g_strcmp0(a->location,TRASH)) {
            if (a->pick.mode==BROWSE) menu_add(u,MENU_RESTORE,"Restore",I_ARROW_UTURN_LEFT,0,FALSE);
            if (single)
                menu_add(u,MENU_ACTION,"Inspector",I_INFORMATION_CIRCLE,ACT_INFO,app_show_inspector(a));
            if (a->pick.mode==BROWSE) menu_add(u,MENU_DELETE_TRASH,"Delete permanently…",I_TRASH,0,FALSE);
            return;
        }
        if (single)
            menu_add(u,MENU_OPEN,e->directory?"Open folder":"Open",e->directory?I_FOLDER_OPEN:I_ARROW_TOP_RIGHT_ON_SQUARE,0,FALSE);
        if (single && !e->directory && a->pick.mode==BROWSE) {
            menu_add(u,MENU_WITH,"Open with…",I_RECTANGLE_GROUP,0,FALSE)->key=g_strdup(e->path);
            menu_add(u,MENU_ACTION,"Preview",I_EYE,ACT_PREVIEW,FALSE);
        }
        menu_add(u,MENU_ACTION,single?"Rename…":"Bulk rename…",I_PENCIL_SQUARE,ACT_RENAME,FALSE);
        if (a->pick.mode==BROWSE) {
            menu_add(u,MENU_ACTION,"Cut",I_SCISSORS,ACT_CUT,FALSE);
            menu_add(u,MENU_ACTION,"Copy",I_DOCUMENT_DUPLICATE,ACT_COPY,FALSE);
        }
        if (single) menu_add(u,MENU_ACTION,"Copy path",I_LINK,ACT_COPY_PATH,FALSE);
        if (single && e->directory) menu_add(u,MENU_ADD_FAVORITE,"Add to favorites",I_STAR,-1,FALSE);
        if (a->pick.mode==BROWSE) {
            if (!single) menu_add(u,MENU_ZIP,"Zip",I_ARCHIVE_BOX_ARROW_DOWN,0,FALSE);
            if (selection_is_archives(a)) {
                menu_add(u,MENU_HERE,"Extract here",I_ARCHIVE_BOX,0,FALSE);
                menu_add(u,MENU_EXTRACT_TO,"Extract in folder…",I_FOLDER_OPEN,0,FALSE);
            }
        }
        if (single) menu_add(u,MENU_ACTION,"Inspector",I_INFORMATION_CIRCLE,ACT_INFO,app_show_inspector(a));
        if (a->pick.mode==BROWSE) menu_add(u,MENU_ACTION,"Trash",I_TRASH,ACT_TRASH,FALSE);
    } else if (item && (item->kind==HEADER || item->kind==RESIZE)) {
        sort_menu(u);
    } else if (in_listing(u,x,y) && a->location) {
        if (strcmp(a->location,TRASH)) {
            menu_add(u,MENU_ACTION,"New folder…",I_FOLDER_PLUS,ACT_NEW,FALSE);
            if (a->pick.mode==BROWSE) menu_add(u,MENU_ACTION,"Paste",I_CLIPBOARD_DOCUMENT,ACT_PASTE,FALSE);
            menu_add(u,MENU_ADD_FAVORITE,"Add this folder to favorites",I_STAR,-2,FALSE);
            menu_add(u,MENU_ACTION,"Open in terminal",I_COMMAND_LINE,ACT_TERMINAL,FALSE);
        }
        menu_add(u,MENU_SORT_BY,"Sort by…",I_BARS_ARROW_DOWN,-1,FALSE);
        menu_add(u,MENU_ACTION,"Refresh",I_ARROW_PATH,ACT_REFRESH,FALSE);
    }
}

static int compare_apps(gconstpointer left, gconstpointer right)
{
    return g_utf8_collate(g_app_info_get_display_name(G_APP_INFO((gpointer)left)),
                          g_app_info_get_display_name(G_APP_INFO((gpointer)right)));
}

static void open_with_menu(Ui *u, const Entry *e, int x, int y, gboolean all)
{
    menu_begin(u,x,y);
    GList *apps=all?g_list_sort(g_app_info_get_all(),compare_apps):g_app_info_get_all_for_type(e->content_type);
    for (GList *it=apps;it;it=it->next) {
        GAppInfo *info=it->data;
        if (!g_app_info_should_show(info) ||
            (all && !g_app_info_supports_files(info) && !g_app_info_supports_uris(info))) continue;
        MenuItem *item=menu_add(u,MENU_APP,g_app_info_get_display_name(info),I_WINDOW,0,FALSE);
        item->handler=g_object_ref(info);
        item->key=g_strdup(e->path);
    }
    g_list_free_full(apps,g_object_unref);
    if (!all) menu_add(u,MENU_OTHER_APPS,"Other applications…",I_SQUARES_2X2,0,FALSE)->key=g_strdup(e->path);
    else if (!u->menu->len) model_notice(u->app,"No installed application can open files.");
}

static void filter_menu(Ui *u, int x, int y)
{
    menu_begin(u,x,y);
    Pick *p=&u->app->pick;
    for (gsize i=0;p->filters&&i<g_variant_n_children(p->filters);++i) {
        GVariant *pair=g_variant_get_child_value(p->filters,i);
        const char *name;
        g_variant_get_child(pair,0,"&s",&name);
        menu_add(u,MENU_CHOOSE_FILTER,name,I_FUNNEL,i,i==(gsize)p->filter);
        g_variant_unref(pair);
    }
}

static void choice_menu(Ui *u, int x, int y, int index)
{
    menu_begin(u,x,y);
    Pick *p=&u->app->pick;
    GVariant *choice=g_variant_get_child_value(p->choices,index);
    const char *key, *ignored, *initial;
    GVariant *options;
    g_variant_get(choice,"(&s&s@a(ss)&s)",&key,&ignored,&options,&initial);
    const char *current=g_hash_table_lookup(p->choice_values,key);
    if (!g_variant_n_children(options)) {
        const char *values[]={"false","true"};
        const char *names[]={"Off","On"};
        const int icons[]={I_MINUS_CIRCLE,I_PLUS_CIRCLE};
        for (int i=0;i<2;++i) {
            MenuItem *row=menu_add(u,MENU_CHOOSE_CHOICE,names[i],icons[i],0,!g_strcmp0(values[i],current));
            row->key=g_strdup(key); row->value=g_strdup(values[i]);
        }
    } else {
        GVariantIter iter;
        const char *id,*name;
        g_variant_iter_init(&iter,options);
        while (g_variant_iter_loop(&iter,"(&s&s)",&id,&name)) {
            MenuItem *row=menu_add(u,MENU_CHOOSE_CHOICE,name,I_ADJUSTMENTS_HORIZONTAL,0,!g_strcmp0(id,current));
            row->key=g_strdup(key); row->value=g_strdup(id);
        }
    }
    g_variant_unref(options);
    g_variant_unref(choice);
}

static void menu_display(Ui *u)
{
    if (!u->menu->len) return;
    u->menu_rows=MIN((int)u->menu->len,MAX(1,(u->height-24)/28));
    u->menu_scroll=CLAMP(u->menu_scroll,0,(int)u->menu->len-u->menu_rows);
    int w=232,h=12+u->menu_rows*28;
    int x=CLAMP(u->mx,4,MAX(4,u->width-w-4));
    int y=CLAMP(u->my,4,MAX(4,u->height-h-4));
    u->layer=2;
    double t = u->app->config.animate ? CLAMP((g_get_monotonic_time()-u->menu_open_at)/95000.0,0,1) : 1;
    u->menu_alpha = 1 - (1-t)*(1-t);
    if (t < 1) u->app->dirty = TRUE;
    outline(u,rect(x,y,w,h),col(u,SURFACE),col(u,LINE),u->app->config.radius+2);
    for (int i=u->menu_scroll;i<u->menu_scroll+u->menu_rows;++i) {
        MenuItem *item=u->menu->pdata[i];
        cui_rect r=rect(x+6,y+6+(i-u->menu_scroll)*28,w-12,28);
        gboolean danger=item->kind==MENU_DELETE_TRASH||(item->kind==MENU_ACTION && item->data==ACT_TRASH);
        cui_color tone=col(u,danger?ERROR_COLOR:TEXT);
        if (i==u->menu_at||contains(r,u->px,u->py))
            paint(u,r,mix(col(u,SURFACE),col(u,danger?ERROR_COLOR:ACCENT),.17f),u->app->config.radius);
        icon(u,x+12,r.y+6,16,item->icon,tone);
        if (item->active) icon(u,x+w-26,r.y+7,14,I_CHECK,col(u,ACCENT));
        label(u,rect(x+35,r.y,w-(item->active?67:45),r.h),item->label,13,tone);
        hit(u,r,MENU_ITEM,i,NULL);
    }
    if ((int)u->menu->len>u->menu_rows) {
        int track=h-14, thumb=MAX(16,track*u->menu_rows/(int)u->menu->len);
        int offset=(track-thumb)*u->menu_scroll/((int)u->menu->len-u->menu_rows);
        paint(u,rect(x+w-6,y+7+offset,3,thumb),col(u,MUTED),1);
    }
    u->layer=0;
}

static void confirm_display(Ui *u)
{
    App *a=u->app;
    u->layer=3;
    g_array_set_size(u->hits,0);
    paint(u,rect(0,0,u->width,u->height),(cui_color){5,3,4,145},0);
    int w=MIN(u->width-30,462),h=159,x=(u->width-w)/2,y=(u->height-h)/2;
    outline(u,rect(x,y,w,h),col(u,SIDEBAR),col(u,LINE),a->config.radius+3);
    const char *title=a->purge?(a->empty_trash?"Empty Trash?":"Delete permanently?"):
        a->confirm_path?"Replace existing file?":a->deferred?"Some names already exist":"Rename favorite";
    label_flags(u,rect(x+18,y+13,w-36,29),title,17,col(u,TEXT),FALSE,TRUE,FALSE);
    if (a->purge) {
        guint count=a->purge->paths->len;
        const char *verb=a->empty_trash?"Empty Trash":"Delete";
        char *message=g_strdup_printf("%u %s will be permanently deleted.",count,count==1?"item":"items");
        label(u,rect(x+18,y+54,w-36,25),message,13,col(u,MUTED));
        g_free(message);
        text_button(u,rect(x+w-128,y+109,110,31),verb,DELETE_TRASH,0,TRUE,TRUE);
        text_button(u,rect(x+w-226,y+109,90,31),"Cancel",DIALOG_CANCEL,0,FALSE,TRUE);
    } else if (a->field==FAVORITE_NAME) {
        edit_display(u,rect(x+18,y+52,w-36,32),14,NULL);
        text_button(u,rect(x+w-108,y+109,90,31),"Rename",DIALOG_CANCEL,2,TRUE,TRUE);
        text_button(u,rect(x+w-207,y+109,90,31),"Cancel",DIALOG_CANCEL,0,FALSE,TRUE);
    } else if (a->confirm_path) {
        char *path=g_filename_display_basename(a->confirm_path);
        label(u,rect(x+18,y+54,w-36,25),path,13,col(u,MUTED));
        g_free(path);
        text_button(u,rect(x+w-108,y+109,90,31),"Replace",CONFLICT,REPLACE,TRUE,TRUE);
        text_button(u,rect(x+w-207,y+109,90,31),"Cancel",DIALOG_CANCEL,0,FALSE,TRUE);
    } else {
        label(u,rect(x+18,y+54,w-36,25),"Choose how to handle conflicts for this operation.",13,col(u,MUTED));
        text_button(u,rect(x+17,y+109,79,31),"Cancel",DIALOG_CANCEL,0,FALSE,TRUE);
        text_button(u,rect(x+w-287,y+109,81,31),"Skip",CONFLICT,SKIP,FALSE,TRUE);
        text_button(u,rect(x+w-197,y+109,92,31),"Replace",CONFLICT,REPLACE,FALSE,TRUE);
        text_button(u,rect(x+w-95,y+109,81,31),"Keep both",CONFLICT,KEEP_BOTH,TRUE,TRUE);
    }
    u->layer=0;
}

static void tooltip(Ui *u)
{
    App *a=u->app;
    Hit *h=at(u,u->px,u->py);
    if (!h || !h->tip || u->menu->len || u->menu_block || u->dragging || u->favorite_moved || !u->tip_ready ||
        u->px<0 || u->py<0 || h->kind==FILE_ROW || h->kind==FAVORITE) return;
    int w=CLAMP((int)renderer_measure(&u->r,h->tip,12,FALSE)+17,48,280),x=CLAMP(u->px-10,4,u->width-w-4);
    int y=u->py+16;
    if (y+24>u->height-3) y=u->py-30;
    u->layer=5;
    outline(u,rect(x,y,w,25),col(u,SURFACE),col(u,LINE),a->config.radius);
    label(u,rect(x+8,y,w-16,25),h->tip,12,col(u,TEXT));
    u->layer=0;
}

Ui *ui_new(App *a, const cui_color *colors)
{
    Ui *u=g_new0(Ui,1);
    u->app=a;
    u->menu=g_ptr_array_new_with_free_func(menu_free);
    u->hits=g_array_new(FALSE,FALSE,sizeof(Hit));
    u->sequence_columns=g_array_new(FALSE,FALSE,sizeof(SequenceColumn));
    g_array_set_clear_func(u->sequence_columns,sequence_column_clear);
    u->thumbs=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,cache_free);
    u->strings=g_string_chunk_new(8192);
    u->edit=cui_edit_create((cui_edit_config){.buffer=u->edit_buffer,.capacity=sizeof u->edit_buffer,.history_bytes=262144,.max_history_steps=24});
    u->resize_col=u->px=u->py=u->sequence_reveal=u->sequence_drag=u->resize_sequence=-1;
    if (!renderer_init(&u->r,&a->config,colors)||!u->edit) {
        ui_free(u);
        return NULL;
    }
    return u;
}

void ui_free(Ui *u)
{
    u->closing=TRUE;
    while (u->thumbs_pending) g_main_context_iteration(NULL,TRUE);
    renderer_clear(&u->r);
    cui_edit_destroy(u->edit);
    g_ptr_array_unref(u->menu); g_array_unref(u->hits); g_array_unref(u->sequence_columns);
    g_hash_table_unref(u->thumbs); g_string_chunk_free(u->strings);
    g_free(u->last_click); g_free(u->visibility_cursor); g_free(u->layout_path);
    g_free(u->favorite_drag); g_free(u->down_file);
    g_free(u->drop_hover); g_free(u->spring_path); g_free(u);
}

void ui_set_scale(Ui *u, double scale)
{
    renderer_set_scale(&u->r,scale);
    ui_leave(u);
}

static void panels(Ui *u, int bottom)
{
    App *a=u->app;
    int room=u->width-235;
    int left=a->sidebar?a->sidebar_width:0, right=app_show_inspector(a)?a->inspector_width:0;
    if (left&&right&&room<270) left=0;
    if (left+right>room) {
        if (left&&right) {
            left=120+(room-270)*(left-120)/(left+right-270);
            right=room-left;
        } else {
            left=MIN(left,room);
            right=MIN(right,room);
        }
    }
    u->side_w=left;
    u->inspect_w=right;
    sidebar(u,54,bottom);
    listing(u,left,54,u->width-left-right,bottom);
    inspector(u,u->width-right,54,right,bottom);
    for (int side=1;side<=2;++side) {
        if ((side==1&&!left)||(side==2&&!right)) continue;
        int edge=side==1?left:u->width-right;
        cui_rect handle=rect(edge-4,54,8,bottom-54);
        if (u->resize_panel==side || contains(handle,u->px,u->py))
            paint(u,rect(edge-1,54,2,bottom-54),col(u,ACCENT),0);
        hit(u,handle,RESIZE_PANEL,side,side==1?"Resize sidebar":"Resize inspector");
    }
}

void ui_draw(Ui *u, cairo_surface_t *surface, int w, int h)
{
    App *a=u->app;
    if (w<80||h<80) return;
    if (u->draw_all && !u->thumbs_pending) {
        g_hash_table_remove_all(u->r.images);
        g_hash_table_remove_all(u->thumbs);
        u->draw_all=FALSE;
    }
    u->width=w; u->height=h; u->ids=0;
    if (g_strcmp0(a->location,u->layout_path) || u->layout_view!=a->view) {
        u->layout_view=a->view;
        g_free(u->layout_path);
        u->layout_path=g_strdup(a->location);
        u->offset_x=0;
        g_array_set_size(u->sequence_columns,0);
        u->sequence_reveal=u->sequence_drag=u->resize_sequence=-1;
        u->resize_col=-1;
        u->zoom_drag=FALSE;
    }
    u->menu_block=!!(a->deferred||a->confirm_path||a->purge||a->field==FAVORITE_NAME);
    if (u->menu_block || a->bulk) g_ptr_array_set_size(u->menu,0);
    u->tip_ready=g_get_monotonic_time()-u->entered_at>550000;
    g_array_set_size(u->hits,0);
    g_string_chunk_clear(u->strings);
    if (!cui_begin_frame(u->r.cui,w,h,0.016f)) return;
    cui_begin_box(u->r.cui,uid(u),(cui_box){.width=w,.height=h});
    toolbar(u);
    int bottom=bottom_bar(u);
    u->content_bottom=bottom;
    panels(u,bottom);
    operation_notice(u,bottom);
    if (a->bulk) bulk_modal(u);
    else u->bulk_y=0;
    if (u->menu_block) confirm_display(u);
    else menu_display(u);
    tooltip(u);
    cui_end_box(u->r.cui);
    renderer_draw(&u->r,surface,cui_end_frame(u->r.cui));
}

static void menu_click(Ui *u, int index)
{
    if (index<0||index>=(int)u->menu->len) return;
    App *a=u->app;
    MenuItem *item=g_ptr_array_steal_index(u->menu,index);
    g_ptr_array_set_size(u->menu,0);
    Entry *e=model_single_selection(a);
    switch (item->kind) {
    case MENU_ACTION: app_action(a,item->data); break;
    case MENU_OPEN: listing_open_entry(u,e); break;
    case MENU_WITH:
    case MENU_OTHER_APPS:
        if (e&&!g_strcmp0(e->path,item->key)) open_with_menu(u,e,u->mx,u->my,item->kind==MENU_OTHER_APPS);
        break;
    case MENU_APP: if (e&&!g_strcmp0(e->path,item->key)) app_open_with(a,e,item->handler); break;
    case MENU_ADD_FAVORITE:
        if (item->data>=0&&(guint)item->data<a->places->len)
            state_favorite(a,((Place *)a->places->pdata[item->data])->path,NULL);
        else if (item->data==-2) state_favorite(a,a->location,NULL);
        else if (e&&e->directory) state_favorite(a,e->path,NULL);
        break;
    case MENU_REMOVE_FAVORITE: state_remove_favorite(a,item->key); break;
    case MENU_RENAME_FAVORITE:
        for (guint i=0;i<a->favorites->len;++i) {
            Place *p=a->favorites->pdata[i];
            if (!strcmp(p->path,item->key)) { app_field(a,FAVORITE_NAME,p->label,p->path); break; }
        }
        break;
    case MENU_ZIP: app_zip(a); break;
    case MENU_HERE: app_archive(a,a->location,model_selection(a)); break;
    case MENU_EXTRACT_TO: app_extract_to(a); break;
    case MENU_RESTORE: app_restore(a,model_selection(a)); break;
    case MENU_DELETE_TRASH: app_trash_confirm(a,FALSE); break;
    case MENU_AUTO_INSPECTOR: app_toggle_auto_inspector(a); break;
    case MENU_UNMOUNT:
        if ((guint)item->data<a->places->len) app_toggle_mount(a,((Place *)a->places->pdata[item->data])->device);
        break;
    case MENU_SORT_BY:
        if (item->data>=0) {
            if ((Column)item->data!=a->sort) model_sort(a,item->data);
        }
        else {
            menu_begin(u,u->mx,u->my);
            sort_menu(u);
        }
        break;
    case MENU_SORT_DIRECTION: model_sort(a,a->sort); break;
    case MENU_CHOOSE_FILTER:
        a->pick.filter=item->data;
        model_filter(a);
        break;
    case MENU_CHOOSE_CHOICE:
        g_hash_table_replace(a->pick.choice_values,g_strdup(item->key),g_strdup(item->value));
        break;
    default: break;
    }
    menu_free(item);
    a->dirty=TRUE;
}

static void adjust_zoom(Ui *u, int x)
{
    int zoom=60+(int)round((x-u->zoom_x)*140.0/u->zoom_w);
    app_set_zoom(u->app,zoom);
}

static void edit_at(Ui *u, int x, gboolean extend)
{
    edit_sync(u);
    int pos=renderer_hit_text(&u->r,u->app->edit,u->edit_size,x-u->edit_left+u->edit_offset);
    cui_edit_state s=cui_edit_get_state(u->edit);
    cui_edit_select_atomic(u->edit,extend?s.anchor:(size_t)pos,pos);
}

static void sequence_select(Ui *u, Entry *entry)
{
    App *a=u->app;
    if (!entry || entry->parent) return;
    int depth=entry->depth;
    gboolean current=depth<(int)a->sequence->len &&
                     !strcmp(entry->path,a->sequence->pdata[depth]);
    u->sequence_reveal=depth+(entry->directory&&!current);
    model_sequence_open(a,entry);
}

static void listing_open_entry(Ui *u, Entry *entry)
{
    if (entry && entry->directory && !entry->parent && u->app->view==SEQUENCE)
        sequence_select(u,entry);
    else if (entry && entry->directory && !entry->parent && u->app->view==TREE)
        model_tree_expand(u->app,entry->path,TRUE);
    else app_open(u->app,entry,TRUE);
}

static void sequence_scroll_to(Ui *u, int column, int y)
{
    if (column<0 || column>=(int)u->app->listing_columns->len) return;
    ListingColumn c=g_array_index(u->app->listing_columns,ListingColumn,column);
    int max=MAX(0,c.count-u->rows_on_page);
    g_array_index(u->sequence_columns,SequenceColumn,column).scroll=
        CLAMP((y-u->list_y)*max/MAX(1,u->list_h-1),0,max);
}

static int sequence_at(Ui *u, int x)
{
    if (x<u->list_x || x>=u->list_x+u->list_w) return -1;
    int position=x-u->list_x+u->offset_x;
    for (guint i=0;i<u->sequence_columns->len;++i) {
        SequenceColumn c=g_array_index(u->sequence_columns,SequenceColumn,i);
        if (position<c.left+c.width) return i;
    }
    return -1;
}

static void click(Ui *u, Hit item, int x, int y, unsigned mods, unsigned long time)
{
    App *a=u->app;
    Place *place=NULL;
    if ((item.kind==PLACE||item.kind==EXPAND||item.kind==MOUNT)&&(guint)item.data<a->places->len)
        place=a->places->pdata[item.data];
    switch (item.kind) {
    case BUTTON: app_action(a,item.data); break;
    case LOCATE: app_action(a,ACT_LOCATION); break;
    case FAVORITE: case PLACE:
        if (item.path||(place&&place->path)) {
            if (a->creating) app_escape(a);
            a->field=NORMAL;
            model_load(a,item.path?item.path:place->path,TRUE);
        }
        break;
    case FAVORITES:
        if (a->location&&item.data==1) state_favorite(a,a->location,NULL);
        break;
    case EXPAND: if (place) model_expand(a,place->path); break;
    case MOUNT: if (place) app_toggle_mount(a,place->device); break;
    case FILE_ROW: {
        int row=model_index(a,item.path);
        if (row>=0) {
            if (a->field==RENAME||a->field==NEW_FOLDER) app_submit(a);
            Entry *e=a->visible->pdata[row];
            gboolean toggle=!!(mods&ControlMask), range=!!(mods&ShiftMask);
            if (!(u->pointer_drag && !toggle && !range))
                model_select(a,row,toggle,range);
            gboolean twice=!toggle&&!range&&u->last_click&&!strcmp(u->last_click,e->path)&&
                           time-u->pressed_at<=(unsigned)a->config.double_click;
            if (twice) {
                g_clear_pointer(&u->last_click,g_free);
                listing_open_entry(u,e);
            } else {
                g_free(u->last_click);
                u->last_click=g_strdup(e->path);
                u->pressed_at=time;
                if (a->view==SEQUENCE&&!toggle&&!range) sequence_select(u,e);
            }
        }
        break;
    }
    case TREE_EXPAND: model_tree_expand(a,item.path,!model_tree_expanded(a,item.path)); break;
    case HEADER: model_sort(a,item.data); break;
    case RESIZE:
        u->resize_col=item.data; u->resize_x=x; u->resize_width=a->column_widths[item.data];
        break;
    case RESIZE_SEQUENCE:
        u->resize_sequence=item.data; u->resize_x=x;
        u->resize_width=u->resize_sequence_width=g_array_index(u->sequence_columns,SequenceColumn,item.data).width;
        break;
    case RESIZE_PANEL:
        u->resize_panel=item.data; u->resize_x=x;
        u->resize_width=item.data==1?u->side_w:u->inspect_w;
        break;
    case SCROLL:
        a->data_scroll=CLAMP((y-u->list_y)*u->list_max/MAX(1,u->list_h-1),0,u->list_max);
        u->page_drag=TRUE;
        break;
    case HSCROLL:
        u->offset_x=CLAMP((x-u->list_x)*u->max_x/MAX(1,u->list_w-1),0,u->max_x);
        u->horizontal_drag=TRUE;
        break;
    case SEQUENCE_SCROLL:
        if (item.data>0) {
            u->sequence_drag=item.data-1;
            sequence_scroll_to(u,u->sequence_drag,y);
        } else model_clear_selection(a);
        break;
    case BULK_SCROLL:
        u->bulk_y=CLAMP((y-u->bulk_top)*u->bulk_max/MAX(1,u->bulk_height-1),0,u->bulk_max);
        break;
    case EDIT:
        edit_at(u,x,mods&ShiftMask);
        u->edit_drag=TRUE;
        break;
    case TOGGLE_SIDEBAR: a->sidebar=!a->sidebar; state_write(a,SAVE_SIDEBAR,NAME); break;
    case VIEW_MENU: view_menu(u,item.bounds.x,item.bounds.y+item.bounds.h+3); break;
    case INSPECT_TAB: a->inspector_tab=item.data; break;
    case INSPECT_OPEN_WITH: {
        Entry *e=model_single_selection(a);
        if (e&&!e->directory) open_with_menu(u,e,item.bounds.x,item.bounds.y+item.bounds.h+4,FALSE);
        break;
    }
    case EMPTY_TRASH: app_trash_confirm(a,TRUE); break;
    case DELETE_TRASH: app_trash_delete(a); break;
    case ZOOM_SLIDER: u->zoom_drag=TRUE; adjust_zoom(u,x); break;
    case MENU_ITEM: menu_click(u,item.data); break;
    case MENU_FILTER: filter_menu(u,x,y); break;
    case MENU_CHOICE: choice_menu(u,x,y,item.data); break;
    case BUTTON_ACCEPT: app_accept(a); break;
    case BUTTON_CANCEL: app_quit(a,1); break;
    case SAVE_FIELD: app_field(a,SAVE_NAME,a->pick.name,NULL); break;
    case BULK_PROP: {
        if (a->field==BULK_EDIT) app_submit(a);
        const BulkRules *rules=&a->bulk_rules;
        g_autofree char *value=NULL;
        switch ((BulkRule)item.data) {
        case BULK_PREFIX: value=g_strdup(rules->prefix); break;
        case BULK_SUFFIX: value=g_strdup(rules->suffix); break;
        case BULK_START: value=g_strdup_printf("%d",rules->start); break;
        case BULK_DIGITS: value=g_strdup_printf("%d",rules->digits); break;
        case BULK_RANDOM: value=g_strdup_printf("%d",rules->random); break;
        default: break;
        }
        a->bulk_edit=-1;
        a->bulk_rule=item.data;
        app_field(a,BULK_EDIT,value,NULL);
        break;
    }
    case BULK_ROW:
        if (a->field==BULK_EDIT) app_submit(a);
        a->bulk_rule=BULK_NO_RULE;
        a->bulk_edit=item.data;
        app_field(a,BULK_EDIT,((Rename *)a->bulk->pdata[item.data])->name,NULL);
        break;
    case BULK_APPLY:
        bulk_apply(a);
        break;
    case BULK_TOGGLE:
        if (a->field==BULK_EDIT) app_submit(a);
        if (item.data==RENAME_BEFORE) a->bulk_rules.before=!a->bulk_rules.before;
        if (item.data==RENAME_AFTER) a->bulk_rules.after=!a->bulk_rules.after;
        if (item.data==RENAME_KEEP_EXT) a->bulk_rules.keep_ext=!a->bulk_rules.keep_ext;
        if (item.data==RENAME_KEEP_NAME) a->bulk_rules.keep_name=!a->bulk_rules.keep_name;
        bulk_rebuild(a,item.data==RENAME_RANDOMIZE);
        break;
    case JOB_CANCEL: job_cancel(a); break;
    case CONFLICT: app_job_policy(a,item.data); break;
    case DIALOG_CANCEL:
        if (item.data==1) { a->field=NORMAL; g_clear_pointer(&a->bulk,g_ptr_array_unref); }
        else if (item.data==2) app_submit(a);
        else app_escape(a);
        break;
    }
}

void ui_pointer(Ui *u, int x, int y, unsigned button, gboolean down, unsigned mods, unsigned long time)
{
    App *a=u->app;
    u->px=x; u->py=y;
    a->dirty=TRUE;
    Hit *current=at(u,x,y);
    if (!down) {
        if (button!=1) return;
        if (u->resize_col>=0 && a->column_widths[u->resize_col]!=u->resize_width)
            state_write(a,SAVE_WIDTH,u->resize_col);
        if (u->resize_sequence>=0) {
            SequenceColumn *column=&g_array_index(u->sequence_columns,SequenceColumn,u->resize_sequence);
            int width=CLAMP(u->resize_width+x-u->resize_x,SEQUENCE_MIN_WIDTH,SEQUENCE_MAX_WIDTH);
            if (width!=u->resize_width) {
                column->saved_width=width;
                state_save_sequence_width(a,column->path,width);
            }
            u->resize_sequence=-1;
        }
        if (u->resize_panel && x!=u->resize_x)
            state_write(a,u->resize_panel==1?SAVE_SIDEBAR_WIDTH:SAVE_INSPECTOR_WIDTH,NAME);
        if (u->zoom_drag) state_write(a,SAVE_ZOOM,NAME);
        if (u->favorite_drag && current && current->kind==FAVORITE) {
            if (u->favorite_moved)
                state_reorder_favorite(a,u->favorite_drag,current->path,y>=current->bounds.y+current->bounds.h/2);
            else if (!strcmp(u->favorite_drag,current->path))
                click(u,*current,x,y,mods,time);
        }
        g_clear_pointer(&u->favorite_drag,g_free);
        u->favorite_moved=FALSE;
        u->resize_col=-1;
        u->resize_panel=0;
        u->zoom_drag=u->edit_drag=FALSE;
        u->page_drag=u->horizontal_drag=FALSE;
        u->sequence_drag=-1;
        if (!u->dragging&&u->down_file&&current&&current->kind==FILE_ROW&&
            !strcmp(u->down_file,current->path)&&!u->menu->len&&!u->menu_block)
            click(u,*current,x,y,mods,time);
        g_clear_pointer(&u->down_file,g_free);
        u->pointer_drag=FALSE;
        return;
    }
    if (button==4||button==5||button==6||button==7) {
        int change=button==4||button==6?-1:1;
        if (u->menu->len) u->menu_scroll+=change*3;
        else if (!u->menu_block) {
            if (a->bulk) u->bulk_y+=change*3;
            else if (mods&ControlMask) app_action(a,change<0?ACT_ZOOM_IN:ACT_ZOOM_OUT);
            else if (button>=6 || (mods&ShiftMask)) u->offset_x=CLAMP(u->offset_x+change*45,0,u->max_x);
            else if (x<u->side_w) a->side_scroll+=change*72;
            else if (in_listing(u,x,y)) {
                if (a->view==SEQUENCE) {
                    int column=sequence_at(u,x);
                    if (column>=0) g_array_index(u->sequence_columns,SequenceColumn,column).scroll+=change*3;
                } else a->data_scroll+=change*(a->view==DETAILS||a->view==TREE?3:1);
            }
        }
        return;
    }
    if (button==3) {
        if (!u->menu_block && !a->bulk) context(u,current,x,y);
        return;
    }
    if (button!=1) return;
    if (u->menu->len) {
        if (current&&current->kind==MENU_ITEM) menu_click(u,current->data);
        else g_ptr_array_set_size(u->menu,0);
        return;
    }
    if (u->menu_block && (!current||(current->kind!=CONFLICT&&current->kind!=DIALOG_CANCEL&&
                                   current->kind!=EDIT&&current->kind!=DELETE_TRASH))) return;
    if (current&&current->kind==FAVORITE) {
        g_free(u->favorite_drag);
        u->favorite_drag=g_strdup(current->path);
        u->down_x=x; u->down_y=y;
        return;
    }
    if (current&&current->kind==FILE_ROW) {
        g_free(u->down_file);
        u->down_file=g_strdup(current->path);
        u->down_x=x; u->down_y=y;
        return;
    }
    if (current) click(u,*current,x,y,mods,time);
    else if (!a->bulk&&in_listing(u,x,y)&&y>=u->list_y&&y<u->list_y+u->list_h&&!(mods&(ControlMask|ShiftMask))) {
        if (a->field==RENAME||a->field==NEW_FOLDER) app_submit(a);
        model_clear_selection(a);
    }
}

void ui_motion(Ui *u, int x, int y, unsigned mods)
{
    App *a=u->app;
    if (x!=u->px||y!=u->py) u->entered_at=g_get_monotonic_time();
    u->px=x; u->py=y;
    a->dirty=TRUE;
    if (u->resize_panel==1) {
        int max=CLAMP(u->width-u->inspect_w-235,120,540);
        a->sidebar_width=CLAMP(u->resize_width+x-u->resize_x,120,max);
    } else if (u->resize_panel==2) {
        int max=CLAMP(u->width-u->side_w-235,150,600);
        a->inspector_width=CLAMP(u->resize_width+u->resize_x-x,150,max);
    } else if (u->resize_col>=0) {
        a->column_widths[u->resize_col]=CLAMP(u->resize_width+x-u->resize_x,48,2000);
    } else if (u->resize_sequence>=0) {
        u->resize_sequence_width=CLAMP(u->resize_width+x-u->resize_x,SEQUENCE_MIN_WIDTH,SEQUENCE_MAX_WIDTH);
    } else if (u->zoom_drag) {
        adjust_zoom(u,x);
    } else if (u->edit_drag && a->field!=NORMAL) {
        edit_at(u,x,TRUE);
    } else if (u->favorite_drag) {
        if (ABS(x-u->down_x)>6||ABS(y-u->down_y)>6) u->favorite_moved=TRUE;
    } else if (u->page_drag) {
        a->data_scroll=CLAMP((y-u->list_y)*u->list_max/MAX(1,u->list_h-1),0,u->list_max);
    } else if (u->horizontal_drag) {
        u->offset_x=CLAMP((x-u->list_x)*u->max_x/MAX(1,u->list_w-1),0,u->max_x);
    } else if (u->sequence_drag>=0) {
        sequence_scroll_to(u,u->sequence_drag,y);
    } else if (u->down_file && !u->dragging && (mods&Button1Mask) &&
               (ABS(x-u->down_x)>6||ABS(y-u->down_y)>6) && a->pick.mode==BROWSE) {
        int row=model_index(a,u->down_file);
        if (row<0 || !g_strcmp0(a->location,TRASH)) return;
        Entry *entry=a->visible->pdata[row];
        if (entry->parent) return;
        if (!g_hash_table_contains(a->selected,u->down_file)) model_select(a,row,FALSE,FALSE);
        GPtrArray *selection=model_selection(a);
        if (selection->len) {
            u->dragging=u->pointer_drag=TRUE;
            g_clear_pointer(&u->last_click,g_free);
            host_drag(a->host,selection,entry,x,y,mods);
        }
        g_ptr_array_unref(selection);
    }
}

void ui_leave(Ui *u)
{
    u->px=u->py=-1;
    u->app->dirty=TRUE;
}

int ui_cursor(Ui *u)
{
    Hit *h=at(u,u->px,u->py);
    if (u->resize_panel || u->resize_col>=0 || u->resize_sequence>=0 ||
        (h&&(h->kind==RESIZE||h->kind==RESIZE_PANEL||h->kind==RESIZE_SEQUENCE))) return 1;
    if (h&&h->kind==EDIT) return 2;
    return 0;
}

void ui_paste_text(Ui *u, const char *value)
{
    if (u->app->field==NORMAL||!value) return;
    edit_sync(u);
    char *valid=g_utf8_make_valid(value,-1);
    for (char *p=valid;*p;++p) if (*p=='\n'||*p=='\r'||*p=='\t') *p=' ';
    cui_edit_insert(u->edit,cui_string(valid));
    g_free(valid);
    edit_changed(u);
}

static gboolean drop_favorite(Ui *u,int x,int y)
{
    Hit *h=at(u,x,y);
    return x>=0&&x<u->side_w&&y>=54&&y<u->height-32&&
           (!h||h->kind==FAVORITE||h->kind==FAVORITES);
}

static gboolean drop_allowed(Ui *u)
{
    App *a=u->app;
    return a->pick.mode==BROWSE && !a->job && !a->bulk && !a->deferred &&
           !a->confirm_path && !a->purge && !u->menu_block && !u->menu->len;
}

static const char *hover_folder(Ui *u,int x,int y)
{
    App *a=u->app;
    Hit *h=at(u,x,y);
    if (!h) return NULL;
    if ((h->kind==FILE_ROW || h->kind==TREE_EXPAND) && g_strcmp0(a->location,TRASH)) {
        Entry *e=model_entry(a,h->path);
        if (e && e->directory) return e->path;
    }
    if ((h->kind==PLACE || h->kind==EXPAND) && (guint)h->data<a->places->len)
        return ((Place *)a->places->pdata[h->data])->path;
    return NULL;
}

char *ui_drop_target(Ui *u,int x,int y)
{
    App *a=u->app;
    if (!drop_allowed(u)) return NULL;
    /* Opening a folder can put a different row under a stationary pointer. */
    if (u->spring_path && ABS(x-u->spring_x)<=3 && ABS(y-u->spring_y)<=3)
        return g_strdup(u->spring_path);
    if (drop_favorite(u,x,y)) return g_strdup(UI_DROP_FAVORITES);
    const char *folder=hover_folder(u,x,y);
    if (folder) return g_strdup(folder);
    if (!in_listing(u,x,y) || !g_strcmp0(a->location,TRASH)) return NULL;
    if (a->view==SEQUENCE) {
        int i=sequence_at(u,x);
        if (a->listing_columns->len && y>=u->list_y && y<u->list_y+u->list_h)
            return g_strdup(g_array_index(a->listing_columns,ListingColumn,
                                          i>=0?i:(int)a->listing_columns->len-1).path);
        return NULL;
    }
    if (a->view==TREE) {
        Hit *h=at(u,x,y);
        Entry *entry=h&&h->kind==FILE_ROW?model_entry(a,h->path):NULL;
        if (entry && entry->depth) return g_path_get_dirname(entry->path);
    }
    return g_strdup(a->pending_location?a->pending_location:a->location);
}

static gboolean path_contains(const char *parent,const char *path)
{
    gsize len=strlen(parent);
    return g_str_has_prefix(path,parent) &&
           (path[len]=='\0' || path[len]=='/' || parent[len-1]=='/');
}

static gboolean dragged_ancestor(GHashTable *paths, const char *path)
{
    g_autofree char *parent=g_strdup(path);
    char *slash;
    while ((slash=strrchr(parent,'/')) && slash!=parent) {
        *slash='\0';
        if (g_hash_table_contains(paths,parent) && !g_file_test(parent,G_FILE_TEST_IS_SYMLINK))
            return TRUE;
    }
    return FALSE;
}

void ui_drop_motion(Ui *u,int x,int y,const GPtrArray *paths)
{
    if (u->spring_path && (ABS(x-u->spring_x)>3 || ABS(y-u->spring_y)>3))
        g_clear_pointer(&u->spring_path,g_free);
    const char *folder=drop_allowed(u)&&!u->spring_path?hover_folder(u,x,y):NULL;
    for (guint i=0;folder && paths && i<paths->len;++i)
        if (path_contains(paths->pdata[i],folder)) folder=NULL;
    if (g_strcmp0(folder,u->drop_hover)) {
        g_free(u->drop_hover);
        u->drop_hover=g_strdup(folder);
        int delay=u->app->config.drag_hover_ms;
        u->drop_at=folder&&delay?g_get_monotonic_time()+delay*1000LL:0;
        u->app->dirty=TRUE;
    }
    if (!u->spring_path) {u->spring_x=x;u->spring_y=y;}
}

void ui_drop_leave(Ui *u)
{
    if (u->drop_hover || u->spring_path) u->app->dirty=TRUE;
    g_clear_pointer(&u->drop_hover,g_free);
    g_clear_pointer(&u->spring_path,g_free);
    u->drop_at=0;
}

void ui_drop_tick(Ui *u,gint64 now)
{
    App *a=u->app;
    if (!u->drop_at || now<u->drop_at) return;
    u->drop_at=0;
    if (!drop_allowed(u) || !u->drop_hover || a->pending_location ||
        g_strcmp0(u->drop_hover,hover_folder(u,u->spring_x,u->spring_y)) ||
        !g_file_test(u->drop_hover,G_FILE_TEST_IS_DIR)) return;
    Entry *entry=model_entry(a,u->drop_hover);
    if (!entry || entry->parent || (a->view!=SEQUENCE && a->view!=TREE)) {
        if (!g_strcmp0(a->location,u->drop_hover)) return;
        model_load(a,u->drop_hover,TRUE);
    } else if (a->view==SEQUENCE) {
        if (entry->depth<(int)a->sequence->len &&
            !strcmp(entry->path,a->sequence->pdata[entry->depth])) return;
        sequence_select(u,entry);
    } else {
        if (model_tree_expanded(a,entry->path)) return;
        model_tree_expand(a,entry->path,TRUE);
    }
    u->spring_path=g_steal_pointer(&u->drop_hover);
}

gboolean ui_drop(Ui *u,GPtrArray *paths,const char *dest,gboolean move)
{
    App *a=u->app;
    gboolean ok=FALSE;
    if (!dest || !drop_allowed(u) || !paths->len) {
        g_ptr_array_unref(paths);
        return FALSE;
    }
    if (!strcmp(dest,UI_DROP_FAVORITES)) {
        for (guint i=0;i<paths->len;++i) {
            if (g_file_test(paths->pdata[i],G_FILE_TEST_IS_DIR)) {
                state_favorite(a,paths->pdata[i],NULL);
                ok=TRUE;
            }
        }
    } else if (g_path_is_absolute(dest) && g_file_test(dest,G_FILE_TEST_IS_DIR)) {
        GHashTable *sources=g_hash_table_new(g_str_hash,g_str_equal);
        for (guint i=0;i<paths->len;++i) g_hash_table_add(sources,paths->pdata[i]);
        GPtrArray *items=g_ptr_array_new_with_free_func(g_free);
        for (guint i=0;i<paths->len;++i) {
            const char *path=paths->pdata[i];
            g_autofree char *parent=g_path_get_dirname(path);
            if (path_contains(path,dest) || (move && !strcmp(parent,dest)) ||
                dragged_ancestor(sources,path)) continue;
            g_ptr_array_add(items,g_strdup(path));
        }
        g_hash_table_unref(sources);
        if (items->len) {app_paste_paths(a,items,move,dest);ok=TRUE;}
        else g_ptr_array_unref(items);
    }
    g_ptr_array_unref(paths);
    return ok;
}

void ui_drag_preview(Ui *u,cairo_surface_t *surface,const Entry *entry,guint count,gboolean copy)
{
    int id=entry_icon(entry);
    Thumbnail *th=u->app->thumbs?preview(u,entry):NULL;
    cui_bitmap image=th?(cui_bitmap){th->pixels,th->width,th->height,(size_t)th->width*4,1}:(cui_bitmap){0};
    renderer_drag_card(&u->r,surface,entry->label,id,icon_color(u,id),image,count,copy);
}

gboolean ui_menu_active(Ui *u) {return u->menu->len>0;}
void ui_drag_ended(Ui *u) {u->dragging=FALSE;g_clear_pointer(&u->down_file,g_free);u->pointer_drag=FALSE;u->app->dirty=TRUE;}

static gboolean sequence_key(Ui *u,unsigned long key,gboolean shift)
{
    App *a=u->app;
    if (!a->listing_columns->len) return FALSE;
    int current=model_index(a,a->cursor);
    Entry *entry=current>=0?a->visible->pdata[current]:NULL;
    int depth=entry?entry->depth:0;
    int next=current;
    ListingColumn col=g_array_index(a->listing_columns,ListingColumn,depth);
    if (!col.count) return FALSE;
    int end=col.start+col.count-1;
    switch (key) {
    case XK_Up: next=current<0?end:MAX(col.start,current-1); break;
    case XK_Down: next=current<0?col.start:MIN(end,current+1); break;
    case XK_Page_Up: next=MAX(col.start,current-MAX(1,u->rows_on_page-1)); break;
    case XK_Page_Down: next=CLAMP(current+MAX(1,u->rows_on_page-1),col.start,end); break;
    case XK_Home: next=col.start; break;
    case XK_End: next=end; break;
    case XK_Left:
        if (depth) next=model_index(a,col.path);
        else u->sequence_reveal=0;
        break;
    case XK_Right:
        if (!entry || !entry->directory || entry->parent) return TRUE;
        if (depth+1<(int)a->listing_columns->len &&
            !strcmp(entry->path,a->sequence->pdata[depth])) {
            ListingColumn child=g_array_index(a->listing_columns,ListingColumn,depth+1);
            if (child.count) next=child.start;
            else u->sequence_reveal=depth+1;
        } else sequence_select(u,entry);
        break;
    default: return FALSE;
    }
    if (next>=0 && next!=current) {
        model_select(a,next,FALSE,shift);
        if (!shift) sequence_select(u,model_entry(a,a->cursor));
    }
    a->dirty=TRUE;
    return TRUE;
}

static void tree_step(Ui *u,gboolean right,gboolean shift)
{
    App *a=u->app;
    int current=model_index(a,a->cursor);
    if (current<0) {model_move_cursor(a,1,shift);return;}
    Entry *entry=a->visible->pdata[current];
    if (entry->parent) return;
    gboolean expanded=entry->directory && model_tree_expanded(a,entry->path);
    if (right && entry->directory) {
        if (!expanded) model_tree_expand(a,entry->path,TRUE);
        else if (current+1<(int)a->visible->len &&
                 ((Entry *)a->visible->pdata[current+1])->depth>entry->depth)
            model_select(a,current+1,FALSE,shift);
    } else if (!right) {
        if (expanded) model_tree_expand(a,entry->path,FALSE);
        else if (entry->depth) {
            g_autofree char *parent=g_path_get_dirname(entry->path);
            model_select(a,model_index(a,parent),FALSE,shift);
        }
    }
}

gboolean ui_key(Ui *u, unsigned long key, unsigned mods, const char *input, int length)
{
    App *a=u->app;
    gboolean ctrl=!!(mods&ControlMask), shift=!!(mods&ShiftMask);
    a->dirty=TRUE;
    if (u->menu->len) {
        if (key==XK_Escape) g_ptr_array_set_size(u->menu,0);
        else if (key==XK_Up||key==XK_Down) {
            int step=key==XK_Up?-1:1, count=(int)u->menu->len;
            int active=u->menu_at>=0?u->menu_at:(step>0?u->menu_scroll-1:u->menu_scroll);
            u->menu_at=(active+step+count)%count;
            if (u->menu_at<u->menu_scroll) u->menu_scroll=u->menu_at;
            else if (u->menu_at>=u->menu_scroll+u->menu_rows) u->menu_scroll=u->menu_at-u->menu_rows+1;
        } else if (key==XK_Return||key==XK_KP_Enter) menu_click(u,u->menu_at>=0?u->menu_at:u->menu_scroll);
        return TRUE;
    }
    if (key==XK_Escape) {
        if (u->dragging) host_drag_cancel(a->host);
        else app_escape(a);
        return TRUE;
    }
    if (a->deferred||a->confirm_path||a->purge) return TRUE;
    if (a->field!=NORMAL) {
        edit_sync(u);
        cui_edit_state s=cui_edit_get_state(u->edit);
        if (key==XK_Return||key==XK_KP_Enter) app_submit(a);
        else if (key==XK_BackSpace) {
            if (ctrl) cui_edit_backspace_word(u->edit); else cui_edit_backspace_grapheme(u->edit);
        } else if ((key==XK_Delete||key==XK_KP_Delete)&&!shift) {
            if (ctrl) cui_edit_delete_word(u->edit); else cui_edit_delete_grapheme(u->edit);
        } else if (key==XK_Left||key==XK_KP_Left)
            cui_edit_move(u->edit,ctrl?CUI_EDIT_UNICODE_WORD_PREVIOUS:CUI_EDIT_GRAPHEME_PREVIOUS,shift);
        else if (key==XK_Right||key==XK_KP_Right)
            cui_edit_move(u->edit,ctrl?CUI_EDIT_UNICODE_WORD_NEXT:CUI_EDIT_GRAPHEME_NEXT,shift);
        else if (key==XK_Home||key==XK_KP_Home) cui_edit_move(u->edit,CUI_EDIT_START,shift);
        else if (key==XK_End||key==XK_KP_End) cui_edit_move(u->edit,CUI_EDIT_END,shift);
        else if (key==XK_Up&&a->field==SEARCH) model_move_cursor(a,-1,shift);
        else if (key==XK_Down&&a->field==SEARCH) model_move_cursor(a,1,shift);
        else if (ctrl&&(key==XK_a||key==XK_A)) cui_edit_select(u->edit,0,strlen(a->edit));
        else if (ctrl&&(key==XK_z||key==XK_Z)) { if (shift) cui_edit_redo(u->edit); else cui_edit_undo(u->edit); }
        else if (ctrl&&(key==XK_y||key==XK_Y)) cui_edit_redo(u->edit);
        else if ((ctrl&&(key==XK_v||key==XK_V))||(shift&&(key==XK_Insert||key==XK_KP_Insert))) host_text_paste(a->host);
        else if ((ctrl&&(key==XK_c||key==XK_C||key==XK_x||key==XK_X||key==XK_Insert||key==XK_KP_Insert))||
                 (shift&&(key==XK_Delete||key==XK_KP_Delete))) {
            GPtrArray *paths=g_ptr_array_new_with_free_func(g_free);
            if (s.anchor!=s.cursor) {
                size_t left=MIN(s.anchor,s.cursor), right=MAX(s.anchor,s.cursor);
                g_ptr_array_add(paths,g_strndup(a->edit+left,right-left));
                host_copy(a->host,paths,FALSE,TRUE);
                if (key==XK_x||key==XK_X||key==XK_Delete||key==XK_KP_Delete) cui_edit_backspace_grapheme(u->edit);
            }
            g_ptr_array_unref(paths);
        } else if (!ctrl&&!(mods&Mod1Mask)&&length>0&&(unsigned char)*input>=0x20) {
            cui_edit_type(u->edit,(cui_str){input,(size_t)length});
        } else return FALSE;
        if (a->field!=NORMAL) edit_changed(u);
        return TRUE;
    }
    if (ctrl || (mods&(Mod1Mask|Mod4Mask))) return FALSE;
    if (a->bulk) {
        if (key==XK_Up) --u->bulk_y;
        else if (key==XK_Down) ++u->bulk_y;
        else if (key==XK_Return||key==XK_KP_Enter) bulk_apply(a);
        else return FALSE;
        return TRUE;
    }
    if (a->view==SEQUENCE && sequence_key(u,key,shift)) return TRUE;
    if (a->view==TREE && (key==XK_Left||key==XK_Right)) {
        tree_step(u,key==XK_Right,shift);
        return TRUE;
    }
    int dy=a->view==ICONS?u->columns:1;
    int dx=a->view==COMPACT?u->rows_on_page:1;
    switch (key) {
    case XK_Up: model_move_cursor(a,-dy,shift); break;
    case XK_Down: model_move_cursor(a,dy,shift); break;
    case XK_Left: model_move_cursor(a,-dx,shift); break;
    case XK_Right: model_move_cursor(a,dx,shift); break;
    case XK_Page_Up: model_move_cursor(a,-dy*MAX(1,u->rows_on_page-1),shift); break;
    case XK_Page_Down: model_move_cursor(a,dy*MAX(1,u->rows_on_page-1),shift); break;
    case XK_Home: model_select(a,0,FALSE,shift); break;
    case XK_End: if (a->visible->len) model_select(a,a->visible->len-1,FALSE,shift); break;
    case XK_Return: case XK_KP_Enter:
        listing_open_entry(u,model_cursor(a));
        break;
    default: return FALSE;
    }
    return TRUE;
}
