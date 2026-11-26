#include "ui.h"
#include "thumbnail.h"
#include "icons.h"

#include <X11/X.h>
#include <X11/keysym.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>

typedef enum {
    BUTTON, LOCATE, SEARCHBOX, FAVORITE, FAVORITES, PLACE, EXPAND, MOUNT, FILE_ROW,
    HEADER, RESIZE, HSCROLL, SCROLL, BULK_SCROLL, EDIT, TOGGLE_SIDEBAR, VIEW_MENU, SORT_MENU,
    INSPECT_TAB, MENU_ITEM, MENU_FILTER, MENU_CHOICE, BUTTON_ACCEPT, BUTTON_CANCEL,
    SAVE_FIELD, BULK_PROP, BULK_ROW, BULK_APPLY, BULK_TOGGLE, JOB_CANCEL,
    CONFLICT, DIALOG_CANCEL
} HitKind;

typedef struct {
    cui_rect bounds;
    HitKind kind;
    int data;
    const char *tip;
} Hit;

typedef enum {
    MENU_ACTION, MENU_OPEN, MENU_WITH, MENU_APP, MENU_CHOOSE_APP, MENU_REVEAL, MENU_ADD_FAVORITE,
    MENU_REMOVE_FAVORITE, MENU_RENAME_FAVORITE, MENU_HERE, MENU_EXTRACT_TO, MENU_RESTORE, MENU_UNMOUNT,
    MENU_SORT_BY, MENU_CHOOSE_FILTER, MENU_CHOOSE_CHOICE
} MenuKind;

typedef struct {
    MenuKind kind;
    char *label, *key, *value;
    GAppInfo *handler;
    int data;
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

struct Ui {
    App *app;
    Renderer r;
    GArray *hits;
    GPtrArray *menu;
    GHashTable *thumbs;
    GStringChunk *strings;
    cui_edit *edit;
    char edit_buffer[8192];
    guint64 ids;
    unsigned thumbs_pending, layer;
    int width, height, px, py, mx, my, menu_at, enter_x, enter_y, down_row, down_x, down_y;
    int list_x, list_y, list_w, list_h, side_w, row_h, columns, rows_on_page, list_max;
    int tree_max, resize_col, resize_width, resize_x, offset_x, max_x, bulk_y, bulk_max, bulk_prop;
    int edit_left, edit_offset;
    float edit_size;
    unsigned long pressed_at;
    gint64 entered_at, menu_open_at;
    float menu_alpha;
    char *last_click, *visibility_cursor;
    gboolean pointer_drag, page_drag, dragging, closing, draw_all, menu_block, tip_ready, after_scroll;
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

static void hit(Ui *u, cui_rect bounds, HitKind kind, int data, const char *tip)
{
    if (bounds.w < 1 || bounds.h < 1) return;
    Hit region = {bounds, kind, data, tip ? g_string_chunk_insert_const(u->strings, tip) : NULL};
    g_array_append_val(u->hits, region);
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
    g_strlcpy(a->edit,text.data ? text.data : "",sizeof a->edit);
    if (a->field == SEARCH) {
        g_free(a->query);
        a->query = g_strdup(a->edit);
        a->data_scroll = 0;
        model_filter(a);
    }
    a->dirty = TRUE;
}

static void submit_edit(Ui *u)
{
    App *a = u->app;
    if (a->field == BULK_EDIT && u->bulk_prop >= 0 && a->bulk) {
        int value = (int)g_ascii_strtoll(a->edit,NULL,10);
        switch (u->bulk_prop) {
        case 0: g_strlcpy(a->bulk_prefix,a->edit,sizeof a->bulk_prefix); break;
        case 1: g_strlcpy(a->bulk_suffix,a->edit,sizeof a->bulk_suffix); break;
        case 2: a->bulk_start = CLAMP(value,0,99999999); break;
        case 3: a->bulk_digits = CLAMP(value,0,12); break;
        case 4: a->bulk_random = CLAMP(value,0,24); break;
        }
        a->field = NORMAL;
        u->bulk_prop = -1;
        bulk_rebuild(a,FALSE);
    } else app_submit(a);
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
    icon_button(u,x,y,I_ARROW_PATH,BUTTON,ACT_REFRESH,"Refresh",TRUE,FALSE); x+=39;
    int w = u->width - 14;
    w-=34; icon_button(u,w,y,I_INFORMATION_CIRCLE,BUTTON,ACT_INFO,"Inspector",TRUE,a->inspector);
    w-=34; icon_button(u,w,y,a->view==ICONS?I_SQUARES_2X2:(a->view==COMPACT?I_VIEW_COLUMNS:I_LIST_BULLET),
                      VIEW_MENU,0,"View options…",TRUE,FALSE);
    w-=34; icon_button(u,w,y,I_MAGNIFYING_GLASS,BUTTON,ACT_SEARCH,"Search…",TRUE,a->field==SEARCH || (a->query && *a->query));
    if (a->config.terminal_button && u->width > 570) {
        w-=34; icon_button(u,w,y,I_COMMAND_LINE,BUTTON,ACT_TERMINAL,"Open in terminal",a->location&&strcmp(a->location,TRASH),FALSE);
    }
    if (a->config.new_button || a->pick.mode == EXTRACT_FOLDER || a->pick.mode == SAVE_FILE || a->pick.mode == OPEN_FOLDER) {
        w-=34; icon_button(u,w,y,I_FOLDER_PLUS,BUTTON,ACT_NEW,"New folder…",a->location&&strcmp(a->location,TRASH),FALSE);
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
        hit(u,row,FAVORITE,i,p->label);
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

static Thumbnail *preview(Ui *u, Entry *e)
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

static void header(Ui *u, int x, int y, int w)
{
    App *a = u->app;
    int nx = x - u->offset_x;
    for (int i = 0; i < a->config.column_count; ++i) {
        Column c = a->config.columns[i];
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
    for (int i = 0; i < a->config.column_count; ++i) {
        Column c = a->config.columns[i];
        nx += width_of(u, c);
        if (nx > x + w) break;
        if (nx > x + 4) hit(u, rect(nx - 4, y, 8, 32), RESIZE, c, "Resize column");
    }
    paint(u, rect(x, y + 33, w, 1), col(u, LINE), 0);
}

static int path_index(App *a, const char *path)
{
    if (path) {
        for (guint i=0;i<a->visible->len;++i) {
            Entry *e=a->visible->pdata[i];
            if (!strcmp(e->path,path)) return i;
        }
    }
    return -1;
}

static void ensure_visible(Ui *u, int capacity)
{
    App *a=u->app;
    if (g_strcmp0(a->cursor,u->visibility_cursor)) {
        g_free(u->visibility_cursor);
        u->visibility_cursor=g_strdup(a->cursor);
        int n=path_index(a,a->cursor);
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

static void scrollbar(Ui *u, int x, int y, int h, int value, int max, HitKind kind, int fixed)
{
    if (max<=0 || h<25) return;
    int thumb=CLAMP((int)(h*(double)fixed/MAX(1,fixed+max)),23,h);
    int pos=(h-thumb)*(double)value/max;
    paint(u,rect(x+3,y+pos,4,thumb),mix(col(u,LINE),col(u,MUTED),.35),2);
    hit(u,rect(x,y,10,h),kind,0,NULL);
}

static void listing(Ui *u, int x, int y, int width, int bottom)
{
    App *a=u->app;
    int itemfont=round(a->config.font_size*a->zoom/100.0);
    int numfont=round(a->config.mono_size*a->zoom/100.0);
    int room=MAX(1,width-9);
    gboolean details=a->view==DETAILS, compact=a->view==COMPACT;
    int colw=compact?MAX(175,a->zoom*2+39):MAX(86,a->zoom+22);
    if (details) {
        int sum=0;
        for (int i=0;i<a->config.column_count;++i) sum+=width_of(u,a->config.columns[i]);
        u->max_x=MAX(0,sum-room);
        u->offset_x=CLAMP(u->offset_x,0,u->max_x);
        header(u,x,y,room);
        y+=34;
        if (u->max_x>0) bottom-=9;
    }
    int h=MAX(0,bottom-y);
    u->list_x=x; u->list_y=y; u->list_h=h; u->list_w=width;
    u->row_h=compact||details?MAX(21,round(a->zoom*.30)):MAX(76,a->zoom+15);
    u->rows_on_page=MAX(1,h/u->row_h);
    u->columns=details?1:MAX(1,room/colw);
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
            gboolean inline_edit=(a->field==RENAME || a->field==NEW_FOLDER) && !g_strcmp0(e->path,a->field_path);
            int fi=entry_icon(e);
            hit(u,b,FILE_ROW,n,e->label);
            if (details) {
                int nx=tx-u->offset_x;
                for (int i=0;i<a->config.column_count;++i) {
                    Column c=a->config.columns[i];
                    int tw=width_of(u,c), sx=nx, ex=MIN(nx+tw,tx+room);
                    int left=MAX(sx,tx);
                    if (ex-left>7) {
                        gboolean numeric=c==SIZE||c==MODIFIED||c==CREATED||c==PERMISSIONS;
                        if (c==NAME&&sx+10>=tx) {
                            int is=MAX(14,round(itemfont*1.22));
                            icon(u,sx+10,ty+(b.h-is)/2,is,fi,icon_color(u,fi));
                        }
                        int start=c==NAME?MAX(tx+1,nx+34):MAX(tx+1,nx+10);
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
                int size=MAX(14,round(itemfont*1.22));
                icon(u,tx+9,ty+(b.h-size)/2+2,size,fi,icon_color(u,fi));
                if (inline_edit) edit_display(u,rect(tx+32,ty+2,colw-39,b.h-2),itemfont,NULL);
                else label(u,rect(tx+33,ty,colw-40,u->row_h),e->label,itemfont,col(u,TEXT));
            } else {
                int glyph=CLAMP(a->zoom*49/100,30,98), image_height=MAX(25,b.h-36);
                Thumbnail *thumb=a->thumbs?preview(u,e):NULL;
                if (thumb) image_at(u,thumb,rect(tx+7,ty+6,colw-14,image_height));
                else centered_icon(u,rect(tx,ty+3,colw,image_height),glyph,fi,icon_color(u,fi));
                if (inline_edit) edit_display(u,rect(tx+7,ty+b.h-26,colw-14,27),itemfont,NULL);
                else label_flags(u,rect(tx+6,ty+b.h-28,colw-12,27),e->label,itemfont,col(u,TEXT),FALSE,FALSE,TRUE);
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
    scrollbar(u,x+width-10,y,h,a->data_scroll,u->list_max,SCROLL,compact?u->columns:u->rows_on_page);
    if (details&&u->max_x>0) {
        int thumb=MAX(32,room*room/(room+u->max_x));
        int pos=(room-thumb)*(double)u->offset_x/u->max_x;
        paint(u,rect(x+pos,bottom+2,thumb,3),mix(col(u,LINE),col(u,MUTED),.35),2);
        hit(u,rect(x,bottom,room,9),HSCROLL,0,NULL);
    }
}

static void inspector(Ui *u, int x, int y, int w, int bottom)
{
    App *a=u->app;
    if (!w) return;
    paint(u,rect(x,y,w,bottom-y),col(u,SIDEBAR),0);
    paint(u,rect(x,y,1,bottom-y),col(u,LINE),0);
    text_button(u,rect(x+13,y+12,(w-33)/2,30),"Details",INSPECT_TAB,0,a->inspector_tab==0,TRUE);
    text_button(u,rect(x+20+(w-33)/2,y+12,(w-33)/2,30),"Preview",INSPECT_TAB,1,a->inspector_tab==1,TRUE);
    Entry *e=model_cursor(a);
    if (!e) {
        label_flags(u,rect(x+8,y+60,w-16,28),"Select an item",13,col(u,MUTED),FALSE,FALSE,TRUE);
        return;
    }
    y+=62;
    Thumbnail *thumb=a->inspector_tab==1?preview(u,e):NULL;
    if (thumb) image_at(u,thumb,rect(x+12,y,w-24,MIN(w,bottom-y-70)));
    else {
        int id=entry_icon(e);
        centered_icon(u,rect(x,y,w,48),38,id,icon_color(u,id));
    }
    y+=thumb?MIN(w,bottom-y-70)+8:50;
    label_flags(u,rect(x+12,y,w-24,30),e->label,15,col(u,TEXT),FALSE,TRUE,TRUE);
    y+=37;
    if (a->inspector_tab==1) {
        text_button(u,rect(x+14,y,w-28,31),"Open in View",BUTTON,ACT_PREVIEW,FALSE,TRUE);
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
    if (a->job) {
        Job *job=a->job;
        g_mutex_lock(&job->lock);
        unsigned total=job->kind==BULK_RENAME?1:job->paths->len;
        unsigned done=job->done+job->failed;
        char *amount=format_size(&a->config,job->bytes);
        char *note=g_strdup_printf("%u / %u  ·  %s  ·  %s",done,total,amount,job->current?job->current:"Preparing…");
        g_mutex_unlock(&job->lock);
        paint(u,rect(40,bottom+10,64,11),col(u,SURFACE),3);
        paint(u,rect(40,bottom+10,total?64*done/total:0,11),col(u,ACCENT),3);
        mono(u,rect(117,bottom,u->width-228,32),note,11,col(u,TEXT));
        text_button(u,rect(u->width-84,bottom+3,73,26),"Cancel",JOB_CANCEL,0,FALSE,TRUE);
        g_free(amount); g_free(note);
    } else if (a->notice) {
        label(u,rect(40,bottom,u->width-57,32),a->notice,12,col(u,ACCENT));
    } else {
        char *size=format_size(&a->config,a->visible_bytes);
        char *space=a->free_known?format_size(&a->config,a->free_bytes):g_strdup("—");
        char *left=g_strdup_printf("%u %s  ·  %s",a->visible->len,a->visible->len==1?"item":"items",size);
        char *right=g_strdup_printf("%s free",space);
        guint selected=g_hash_table_size(a->selected);
        char *sel=selected?g_strdup_printf("%u selected",selected):NULL;
        int rw=renderer_measure(&u->r,right,11,TRUE)+8;
        mono(u,rect(40,bottom,240,32),left,11,col(u,MUTED));
        mono(u,rect(u->width-rw-11,bottom,rw,32),right,11,col(u,MUTED));
        if (sel && u->width>530) mono(u,rect(278,bottom,140,32),sel,11,col(u,ACCENT));
        g_free(size); g_free(space); g_free(left); g_free(right); g_free(sel);
    }
    return bottom;
}

static void bulk_screen(Ui *u, int top, int bottom)
{
    App *a=u->app;
    const int x=22,w=u->width-44;
    char *title=g_strdup_printf("Rename %u items",a->bulk->len);
    label_flags(u,rect(x,top+10,w,31),title,20,col(u,TEXT),FALSE,TRUE,FALSE);
    g_free(title);
    const char *names[]={"Prefix","Suffix","Start at","Digits","Random length"};
    char *values[]={a->bulk_prefix,a->bulk_suffix,g_strdup_printf("%d",a->bulk_start),
                    g_strdup_printf("%d",a->bulk_digits),g_strdup_printf("%d",a->bulk_random)};
    int each=(w-32)/5;
    for (int i=0;i<5;++i) {
        int left=x+i*(each+8);
        heading(u,left,top+50,each,names[i]);
        cui_rect b=rect(left,top+73,each,30);
        if (a->field==BULK_EDIT&&u->bulk_prop==i) edit_display(u,b,13,NULL);
        else {
            outline(u,b,col(u,SURFACE),col(u,LINE),a->config.radius);
            label(u,rect(left+9,top+73,each-18,30),*values[i]?values[i]:"—",13,col(u,TEXT));
            hit(u,b,BULK_PROP,i,NULL);
        }
    }
    for (int i=2;i<5;++i) g_free(values[i]);
    text_button(u,rect(x,top+114,94,28),"Before",BULK_TOGGLE,0,a->bulk_before,TRUE);
    text_button(u,rect(x+102,top+114,94,28),"After",BULK_TOGGLE,1,a->bulk_after,TRUE);
    text_button(u,rect(x+204,top+114,123,28),"Keep extension",BULK_TOGGLE,2,a->bulk_keep_ext,TRUE);
    text_button(u,rect(x+335,top+114,105,28),"Randomize",BULK_TOGGLE,3,FALSE,a->bulk_random>0);
    int y=top+158;
    heading(u,x+8,y,w/2,"ORIGINAL");
    heading(u,x+8+w/2,y,w/2,"NEW NAME");
    y+=27;
    int rows=MAX(0,(bottom-y-54)/30);
    u->bulk_max=MAX(0,(int)a->bulk->len-rows);
    u->bulk_y=CLAMP(u->bulk_y,0,u->bulk_max);
    for (int i=u->bulk_y;i<(int)a->bulk->len&&i<u->bulk_y+rows;++i,y+=30) {
        Rename *r=a->bulk->pdata[i];
        if (i%2==0) paint(u,rect(x,y,w,29),col(u,SIDEBAR),a->config.radius);
        label(u,rect(x+8,y,w/2-13,29),r->source_name,13,col(u,MUTED));
        cui_rect b=rect(x+w/2,y,w/2-14,29);
        if (a->field==BULK_EDIT&&a->bulk_edit==i) edit_display(u,b,13,NULL);
        else {
            int warning=r->problem?MIN(100,w/4):0;
            label(u,rect(b.x+8,y,b.w-warning-12,29),r->name,13,col(u,r->problem?ERROR_COLOR:TEXT));
            if (r->problem) label(u,rect(b.x+b.w-warning,y,warning,29),r->problem,11,col(u,ERROR_COLOR));
            hit(u,b,BULK_ROW,i,"Edit planned name…");
        }
    }
    scrollbar(u,u->width-19,top+185,MAX(0,bottom-top-239),u->bulk_y,u->bulk_max,BULK_SCROLL,rows);
    gboolean ready=TRUE;
    for (guint i=0;i<a->bulk->len;++i) {
        Rename *r=a->bulk->pdata[i];
        if (r->problem) ready=FALSE;
    }
    text_button(u,rect(u->width-234,bottom-43,100,32),"Cancel",DIALOG_CANCEL,1,FALSE,TRUE);
    text_button(u,rect(u->width-125,bottom-43,104,32),"Rename",BULK_APPLY,0,TRUE,ready);
}

static void menu_free(gpointer data)
{
    MenuItem *item=data;
    g_free(item->label); g_free(item->key); g_free(item->value);
    g_clear_object(&item->handler);
    g_free(item);
}

static MenuItem *menu_add(Ui *u, MenuKind kind, const char *text, int data, gboolean active)
{
    MenuItem *item=g_new0(MenuItem,1);
    item->label=g_strdup(text);
    item->kind=kind; item->data=data; item->active=active;
    g_ptr_array_add(u->menu,item);
    return item;
}

static void menu_begin(Ui *u, int x, int y)
{
    g_ptr_array_set_size(u->menu,0);
    u->mx=x; u->my=y;
    u->menu_at=-1;
    u->menu_open_at=g_get_monotonic_time();
    u->app->dirty=TRUE;
}

static void view_menu(Ui *u, int x, int y)
{
    App *a=u->app;
    menu_begin(u,x,y);
    menu_add(u,MENU_ACTION,"Details",ACT_DETAILS,a->view==DETAILS);
    menu_add(u,MENU_ACTION,"Icons",ACT_ICONS,a->view==ICONS);
    menu_add(u,MENU_ACTION,"Compact",ACT_COMPACT,a->view==COMPACT);
    menu_add(u,MENU_ACTION,"Show hidden files",ACT_HIDDEN,a->hidden);
    menu_add(u,MENU_ACTION,"Show thumbnails",ACT_THUMBS,a->thumbs);
    menu_add(u,MENU_ACTION,"Zoom in",ACT_ZOOM_IN,FALSE);
    menu_add(u,MENU_ACTION,"Zoom out",ACT_ZOOM_OUT,FALSE);
    menu_add(u,MENU_ACTION,"Reset zoom",ACT_ZOOM_RESET,FALSE);
    menu_add(u,MENU_SORT_BY,"Sort by…",-1,FALSE);
}

static void context(Ui *u, Hit *item, int x, int y)
{
    App *a=u->app;
    menu_begin(u,x,y);
    if (item && item->kind==FAVORITE) {
        menu_add(u,MENU_RENAME_FAVORITE,"Rename favorite…",item->data,FALSE);
        menu_add(u,MENU_REMOVE_FAVORITE,"Remove favorite",item->data,FALSE);
    } else if (item&&(item->kind==PLACE||item->kind==MOUNT||item->kind==EXPAND)) {
        Place *p=a->places->pdata[item->data];
        if (p->path) menu_add(u,MENU_ADD_FAVORITE,"Add to favorites",item->data,FALSE);
        if (p->mount&&p->device) menu_add(u,MENU_UNMOUNT,p->path?"Unmount":"Mount",item->data,FALSE);
    } else if (item&&item->kind==FILE_ROW) {
        Entry *e=a->visible->pdata[item->data];
        if (!g_hash_table_contains(a->selected,e->path)) model_select(a,item->data,FALSE,FALSE);
        if (!g_strcmp0(a->location,TRASH)) {
            menu_add(u,MENU_RESTORE,"Restore",0,FALSE);
            menu_add(u,MENU_ACTION,"Inspector",ACT_INFO,a->inspector);
            return;
        }
        menu_add(u,MENU_OPEN,e->directory?"Open folder":"Open",0,FALSE);
        if (!e->directory && a->pick.mode==BROWSE) {
            menu_add(u,MENU_WITH,"Open with…",0,FALSE);
            menu_add(u,MENU_ACTION,"Preview",ACT_PREVIEW,FALSE);
        }
        menu_add(u,MENU_ACTION,g_hash_table_size(a->selected)>1?"Bulk rename…":"Rename…",ACT_RENAME,FALSE);
        if (a->pick.mode==BROWSE) {
            menu_add(u,MENU_ACTION,"Cut",ACT_CUT,FALSE);
            menu_add(u,MENU_ACTION,"Copy",ACT_COPY,FALSE);
        }
        menu_add(u,MENU_ACTION,"Copy path",ACT_COPY_PATH,FALSE);
        if (e->directory) menu_add(u,MENU_ADD_FAVORITE,"Add to favorites",-1,FALSE);
        if (!e->directory && archive_supported(e->name) && a->pick.mode==BROWSE) {
            menu_add(u,MENU_HERE,"Extract here",0,FALSE);
            menu_add(u,MENU_EXTRACT_TO,"Extract in folder…",0,FALSE);
        }
        if (a->pick.mode==BROWSE) menu_add(u,MENU_ACTION,"Move to Trash",ACT_TRASH,FALSE);
        menu_add(u,MENU_ACTION,"Inspector",ACT_INFO,a->inspector);
    } else if (item && (item->kind==HEADER || item->kind==RESIZE)) {
        for (int c=0;c<COLUMN_COUNT;++c) menu_add(u,MENU_SORT_BY,column_labels[c],c,(int)a->sort==c);
    } else if (x>=u->side_w && a->location && strcmp(a->location,TRASH)) {
        menu_add(u,MENU_ACTION,"New folder…",ACT_NEW,FALSE);
        if (a->pick.mode==BROWSE) menu_add(u,MENU_ACTION,"Paste",ACT_PASTE,FALSE);
        menu_add(u,MENU_ADD_FAVORITE,"Add this folder to favorites",-2,FALSE);
        menu_add(u,MENU_ACTION,"Open in terminal",ACT_TERMINAL,FALSE);
        menu_add(u,MENU_ACTION,"Refresh",ACT_REFRESH,FALSE);
    }
}

static void filter_menu(Ui *u, int x, int y)
{
    menu_begin(u,x,y);
    Pick *p=&u->app->pick;
    for (gsize i=0;p->filters&&i<g_variant_n_children(p->filters);++i) {
        GVariant *pair=g_variant_get_child_value(p->filters,i);
        const char *name;
        g_variant_get_child(pair,0,"&s",&name);
        menu_add(u,MENU_CHOOSE_FILTER,name,i,i==(gsize)p->filter);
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
        for (int i=0;i<2;++i) {
            MenuItem *row=menu_add(u,MENU_CHOOSE_CHOICE,names[i],0,!g_strcmp0(values[i],current));
            row->key=g_strdup(key); row->value=g_strdup(values[i]);
        }
    } else {
        GVariantIter iter;
        const char *id,*name;
        g_variant_iter_init(&iter,options);
        while (g_variant_iter_loop(&iter,"(&s&s)",&id,&name)) {
            MenuItem *row=menu_add(u,MENU_CHOOSE_CHOICE,name,0,!g_strcmp0(id,current));
            row->key=g_strdup(key); row->value=g_strdup(id);
        }
    }
    g_variant_unref(options);
    g_variant_unref(choice);
}

static void menu_display(Ui *u)
{
    if (!u->menu->len) return;
    int w=232,h=12+(int)u->menu->len*28;
    int x=CLAMP(u->mx,4,MAX(4,u->width-w-4));
    int y=CLAMP(u->my,4,MAX(4,u->height-h-4));
    u->layer=2;
    double t = u->app->config.animate ? CLAMP((g_get_monotonic_time()-u->menu_open_at)/95000.0,0,1) : 1;
    u->menu_alpha = 1 - (1-t)*(1-t);
    if (t < 1) u->app->dirty = TRUE;
    outline(u,rect(x,y,w,h),col(u,SURFACE),col(u,LINE),u->app->config.radius+2);
    for (guint i=0;i<u->menu->len;++i) {
        MenuItem *item=u->menu->pdata[i];
        cui_rect r=rect(x+6,y+6+(int)i*28,w-12,28);
        if ((int)i==u->menu_at||contains(r,u->px,u->py))
            paint(u,r,mix(col(u,SURFACE),col(u,ACCENT),.17f),u->app->config.radius);
        if (item->active) icon(u,x+13,r.y+7,15,I_CHECK,col(u,ACCENT));
        label(u,rect(x+35,r.y,w-45,r.h),item->label,13,col(u,TEXT));
        hit(u,r,MENU_ITEM,i,NULL);
    }
    u->layer=0;
}

static void confirm_display(Ui *u)
{
    App *a=u->app;
    if (!a->deferred && !a->confirm_path && a->field!=FAVORITE_NAME) return;
    u->layer=3;
    u->menu_block=TRUE;
    paint(u,rect(0,0,u->width,u->height),(cui_color){5,3,4,145},0);
    int w=MIN(u->width-30,462),h=159,x=(u->width-w)/2,y=(u->height-h)/2;
    outline(u,rect(x,y,w,h),col(u,SIDEBAR),col(u,LINE),a->config.radius+3);
    const char *title=a->confirm_path?"Replace existing file?":a->deferred?"Some names already exist":"Rename favorite";
    label_flags(u,rect(x+18,y+13,w-36,29),title,17,col(u,TEXT),FALSE,TRUE,FALSE);
    if (a->field==FAVORITE_NAME) {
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
    if (!h || !h->tip || u->menu->len || u->menu_block || u->dragging || !u->tip_ready ||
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
    u->thumbs=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,cache_free);
    u->strings=g_string_chunk_new(8192);
    u->edit=cui_edit_create((cui_edit_config){.buffer=u->edit_buffer,.capacity=sizeof u->edit_buffer,.history_bytes=262144,.max_history_steps=24});
    u->resize_col=u->down_row=u->px=u->py=u->bulk_prop=-1;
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
    g_ptr_array_unref(u->menu); g_array_unref(u->hits);
    g_hash_table_unref(u->thumbs); g_string_chunk_free(u->strings);
    g_free(u->last_click); g_free(u->visibility_cursor); g_free(u);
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
    u->menu_block=!!(a->deferred||a->confirm_path||a->field==FAVORITE_NAME);
    u->tip_ready=g_get_monotonic_time()-u->entered_at>550000;
    g_array_set_size(u->hits,0);
    g_string_chunk_clear(u->strings);
    if (!cui_begin_frame(u->r.cui,w,h,0.016f)) return;
    cui_begin_box(u->r.cui,uid(u),(cui_box){.width=w,.height=h});
    if (!a->bulk) toolbar(u);
    int bottom=bottom_bar(u);
    if (a->bulk) bulk_screen(u,0,bottom);
    else {
        u->side_w=a->sidebar&&w>=530?MIN(a->config.sidebar_width,w/3):0;
        int inspect=a->inspector&&w>=650?MIN(a->config.inspector_width,w/3):0;
        sidebar(u,54,bottom);
        listing(u,u->side_w,54,w-u->side_w-inspect,bottom);
        inspector(u,w-inspect,54,inspect,bottom);
    }
    menu_display(u);
    confirm_display(u);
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
    Entry *e=model_cursor(a);
    switch (item->kind) {
    case MENU_ACTION: app_action(a,item->data); break;
    case MENU_OPEN: app_open(a,e,TRUE); break;
    case MENU_WITH:
        if (e) {
            int x=u->mx,y=u->my;
            menu_begin(u,x,y);
            GList *apps=g_app_info_get_all_for_type(e->content_type);
            for (GList *it=apps;it&&u->menu->len<9;it=it->next) {
                GAppInfo *info=it->data;
                if (!g_app_info_should_show(info)) continue;
                menu_add(u,MENU_APP,g_app_info_get_display_name(info),0,FALSE)->handler=g_object_ref(info);
            }
            g_list_free_full(apps,g_object_unref);
            if (!u->menu->len) model_notice(a,"No installed application handles this type.");
        }
        break;
    case MENU_APP: if (e) app_open_with(a,e,item->handler); break;
    case MENU_ADD_FAVORITE:
        if (item->data>=0&&(guint)item->data<a->places->len)
            model_favorite(a,((Place *)a->places->pdata[item->data])->path,NULL);
        else if (item->data==-2) model_favorite(a,a->location,NULL);
        else if (e&&e->directory) model_favorite(a,e->path,NULL);
        state_favorites(a);
        break;
    case MENU_REMOVE_FAVORITE: model_forget_favorite(a,item->data); break;
    case MENU_RENAME_FAVORITE:
        if ((guint)item->data<a->favorites->len) {
            Place *p=a->favorites->pdata[item->data];
            app_field(a,FAVORITE_NAME,p->label,p->path);
        }
        break;
    case MENU_HERE: app_archive(a,a->location,model_selection(a)); break;
    case MENU_EXTRACT_TO: app_extract_to(a); break;
    case MENU_RESTORE: app_restore(a,model_selection(a)); break;
    case MENU_UNMOUNT:
        if ((guint)item->data<a->places->len) app_toggle_mount(a,((Place *)a->places->pdata[item->data])->device);
        break;
    case MENU_SORT_BY:
        if (item->data>=0) model_sort(a,item->data);
        else {
            menu_begin(u,u->mx,u->my);
            for (int c=0;c<COLUMN_COUNT;++c) menu_add(u,MENU_SORT_BY,column_labels[c],c,(int)a->sort==c);
        }
        break;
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

static void click(Ui *u, Hit item, int x, int y, unsigned mods, unsigned long time)
{
    App *a=u->app;
    Place *place=NULL;
    if (item.kind==FAVORITE&&(guint)item.data<a->favorites->len) place=a->favorites->pdata[item.data];
    if ((item.kind==PLACE||item.kind==EXPAND||item.kind==MOUNT)&&(guint)item.data<a->places->len)
        place=a->places->pdata[item.data];
    switch (item.kind) {
    case BUTTON: app_action(a,item.data); break;
    case LOCATE: app_action(a,ACT_LOCATION); break;
    case SEARCHBOX: app_action(a,ACT_SEARCH); break;
    case FAVORITE: case PLACE:
        if (place&&place->path) {
            if (a->creating) app_escape(a);
            a->field=NORMAL;
            model_load(a,place->path,TRUE);
        }
        break;
    case FAVORITES:
        if (a->location&&item.data==1) { model_favorite(a,a->location,NULL); state_favorites(a); }
        break;
    case EXPAND: if (place) model_expand(a,place->path); break;
    case MOUNT: if (place) app_toggle_mount(a,place->device); break;
    case FILE_ROW:
        if ((guint)item.data<a->visible->len) {
            if (a->field==RENAME||a->field==NEW_FOLDER) submit_edit(u);
            Entry *e=a->visible->pdata[item.data];
            gboolean toggle=!!(mods&ControlMask), range=!!(mods&ShiftMask);
            if (!(u->down_row==item.data && u->pointer_drag && !toggle && !range))
                model_select(a,item.data,toggle,range);
            if (!toggle&&!range&&u->last_click&&!strcmp(u->last_click,e->path)&&
                time-u->pressed_at<=(unsigned)a->config.double_click) {
                g_clear_pointer(&u->last_click,g_free);
                app_open(a,e,TRUE);
            } else {
                g_free(u->last_click);
                u->last_click=g_strdup(e->path);
                u->pressed_at=time;
            }
        }
        break;
    case HEADER: model_sort(a,item.data); break;
    case RESIZE:
        u->resize_col=item.data; u->resize_x=x; u->resize_width=a->column_widths[item.data];
        break;
    case SCROLL:
        a->data_scroll=CLAMP((y-u->list_y)*u->list_max/MAX(1,u->list_h-1),0,u->list_max);
        u->page_drag=TRUE;
        break;
    case HSCROLL:
        u->offset_x=CLAMP((x-u->list_x)*u->max_x/MAX(1,u->list_w-9),0,u->max_x);
        break;
    case BULK_SCROLL:
        u->bulk_y=CLAMP((y-185)*u->bulk_max/MAX(1,u->height-271),0,u->bulk_max);
        break;
    case EDIT: {
        edit_sync(u);
        int pos=renderer_hit_text(&u->r,a->edit,u->edit_size,x-u->edit_left+u->edit_offset);
        cui_edit_state s=cui_edit_get_state(u->edit);
        cui_edit_select(u->edit,mods&ShiftMask?s.anchor:(size_t)pos,pos);
        break;
    }
    case TOGGLE_SIDEBAR: a->sidebar=!a->sidebar; state_write(a); break;
    case VIEW_MENU: view_menu(u,item.bounds.x,item.bounds.y+item.bounds.h+3); break;
    case SORT_MENU: context(u,&item,x,y); break;
    case INSPECT_TAB: a->inspector_tab=item.data; break;
    case MENU_ITEM: menu_click(u,item.data); break;
    case MENU_FILTER: filter_menu(u,x,y); break;
    case MENU_CHOICE: choice_menu(u,x,y,item.data); break;
    case BUTTON_ACCEPT: app_accept(a); break;
    case BUTTON_CANCEL: app_quit(a,1); break;
    case SAVE_FIELD: app_field(a,SAVE_NAME,a->pick.name,NULL); break;
    case BULK_PROP: {
        char *value=NULL;
        if (item.data==0) value=g_strdup(a->bulk_prefix);
        if (item.data==1) value=g_strdup(a->bulk_suffix);
        if (item.data>=2) value=g_strdup_printf("%d",item.data==2?a->bulk_start:item.data==3?a->bulk_digits:a->bulk_random);
        a->bulk_edit=-1;
        u->bulk_prop=item.data;
        app_field(a,BULK_EDIT,value,NULL);
        g_free(value);
        break;
    }
    case BULK_ROW:
        u->bulk_prop=-1;
        a->bulk_edit=item.data;
        app_field(a,BULK_EDIT,((Rename *)a->bulk->pdata[item.data])->name,NULL);
        break;
    case BULK_APPLY:
        if (a->field==BULK_EDIT) submit_edit(u);
        bulk_apply(a);
        break;
    case BULK_TOGGLE:
        if (a->field==BULK_EDIT) submit_edit(u);
        if (item.data==0) a->bulk_before=!a->bulk_before;
        if (item.data==1) a->bulk_after=!a->bulk_after;
        if (item.data==2) a->bulk_keep_ext=!a->bulk_keep_ext;
        bulk_rebuild(a,item.data==3);
        break;
    case JOB_CANCEL: job_cancel(a); break;
    case CONFLICT: app_job_policy(a,item.data); break;
    case DIALOG_CANCEL:
        if (item.data==1) { a->field=NORMAL; g_clear_pointer(&a->bulk,g_ptr_array_unref); }
        else if (item.data==2) submit_edit(u);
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
        if (u->resize_col>=0) state_write(a);
        u->resize_col=-1;
        u->page_drag=FALSE;
        if (button==1&&!u->dragging&&u->down_row>=0&&current&&current->kind==FILE_ROW&&
            current->data==u->down_row&&!u->menu->len&&!u->menu_block)
            click(u,*current,x,y,mods,time);
        u->down_row=-1;
        u->pointer_drag=FALSE;
        return;
    }
    if (button==4||button==5||button==6||button==7) {
        int change=button==4||button==6?-1:1;
        if (mods&ControlMask) app_action(a,change<0?ACT_ZOOM_IN:ACT_ZOOM_OUT);
        else if (!u->menu->len&&!u->menu_block) {
            if (a->bulk) u->bulk_y+=change*3;
            else if (button>=6 || (mods&ShiftMask)) u->offset_x=CLAMP(u->offset_x+change*45,0,u->max_x);
            else if (x<u->side_w) a->side_scroll+=change*72;
            else a->data_scroll+=change*(a->view==DETAILS?3:1);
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
    if (u->menu_block && (!current||(current->kind!=CONFLICT&&current->kind!=DIALOG_CANCEL&&current->kind!=EDIT))) return;
    if (current&&current->kind==FILE_ROW) {
        u->down_row=current->data;
        u->down_x=x; u->down_y=y;
        return;
    }
    if (current) click(u,*current,x,y,mods,time);
    else if (!a->bulk&&x>=u->side_w&&y>=u->list_y&&y<u->list_y+u->list_h&&!(mods&(ControlMask|ShiftMask))) {
        if (a->field==RENAME||a->field==NEW_FOLDER) submit_edit(u);
        g_hash_table_remove_all(a->selected);
        g_clear_pointer(&a->cursor,g_free);
    }
}

void ui_motion(Ui *u, int x, int y, unsigned mods)
{
    App *a=u->app;
    if (x!=u->px||y!=u->py) u->entered_at=g_get_monotonic_time();
    u->px=x; u->py=y;
    a->dirty=TRUE;
    if (u->resize_col>=0) {
        a->column_widths[u->resize_col]=CLAMP(u->resize_width+x-u->resize_x,48,2000);
    } else if (u->page_drag) {
        a->data_scroll=CLAMP((y-u->list_y)*u->list_max/MAX(1,u->list_h-1),0,u->list_max);
    } else if (u->down_row>=0 && !u->dragging && (mods&Button1Mask) &&
               (ABS(x-u->down_x)>6||ABS(y-u->down_y)>6) &&
               (guint)u->down_row<a->visible->len && a->pick.mode==BROWSE) {
        Entry *e=a->visible->pdata[u->down_row];
        if (!g_hash_table_contains(a->selected,e->path)) model_select(a,u->down_row,FALSE,FALSE);
        GPtrArray *selection=model_selection(a);
        if (selection->len) {
            u->dragging=u->pointer_drag=TRUE;
            host_drag(a->host,selection);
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
    if (u->resize_col>=0 || (h&&h->kind==RESIZE)) return 1;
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

gboolean ui_drop_available(Ui *u,int x,int y)
{
    return u->app->pick.mode==BROWSE&&!(u->app->bulk||u->menu_block||u->menu->len)&&
           (drop_favorite(u,x,y)||(x>=0&&y>=54&&x<u->width&&y<u->height-32&&u->app->location));
}

gboolean ui_drop(Ui *u,GPtrArray *paths,int x,int y,gboolean move)
{
    App *a=u->app;
    gboolean ok=FALSE;
    if (!ui_drop_available(u,x,y)) {
        g_ptr_array_unref(paths);
        return FALSE;
    }
    if (drop_favorite(u,x,y)) {
        for (guint i=0;i<paths->len;++i) {
            if (g_file_test(paths->pdata[i],G_FILE_TEST_IS_DIR)) {
                model_favorite(a,paths->pdata[i],NULL);
                ok=TRUE;
            }
        }
        if (ok) state_favorites(a);
        g_ptr_array_unref(paths);
    } else if (paths->len) {
        const char *dest=a->location;
        Hit *h=at(u,x,y);
        if (h&&h->kind==FILE_ROW&&(guint)h->data<a->visible->len) {
            Entry *e=a->visible->pdata[h->data];
            if (e->directory) dest=e->path;
        } else if (h&&h->kind==PLACE&&(guint)h->data<a->places->len) {
            Place *p=a->places->pdata[h->data];
            if (p->path) dest=p->path;
        }
        if (!g_strcmp0(dest,TRASH)) g_ptr_array_unref(paths);
        else { app_paste_paths(a,paths,move,dest); ok=TRUE; }
    } else g_ptr_array_unref(paths);
    return ok;
}

gboolean ui_dragging(Ui *u) {return u->dragging;}
void ui_drag_ended(Ui *u) {u->dragging=FALSE;u->down_row=-1;u->pointer_drag=FALSE;u->app->dirty=TRUE;}

gboolean ui_key(Ui *u, unsigned long key, unsigned mods, const char *input, int length)
{
    App *a=u->app;
    gboolean ctrl=!!(mods&ControlMask), shift=!!(mods&ShiftMask);
    a->dirty=TRUE;
    if (u->menu->len) {
        if (key==XK_Escape) g_ptr_array_set_size(u->menu,0);
        else if (key==XK_Up) u->menu_at=(u->menu_at+(int)u->menu->len-1)%(int)u->menu->len;
        else if (key==XK_Down) u->menu_at=(u->menu_at+1)%(int)u->menu->len;
        else if (key==XK_Return||key==XK_KP_Enter) menu_click(u,MAX(0,u->menu_at));
        return TRUE;
    }
    if (key==XK_Escape) {
        if (u->dragging) host_drag_cancel(a->host);
        else app_escape(a);
        return TRUE;
    }
    if (a->deferred||a->confirm_path) return TRUE;
    if (a->field!=NORMAL) {
        edit_sync(u);
        cui_edit_state s=cui_edit_get_state(u->edit);
        if (key==XK_Return||key==XK_KP_Enter) submit_edit(u);
        else if (key==XK_BackSpace) cui_edit_backspace(u->edit);
        else if (key==XK_Delete||key==XK_KP_Delete) cui_edit_delete(u->edit);
        else if (key==XK_Left) cui_edit_move(u->edit,ctrl?CUI_EDIT_WORD_PREVIOUS:CUI_EDIT_GRAPHEME_PREVIOUS,shift);
        else if (key==XK_Right) cui_edit_move(u->edit,ctrl?CUI_EDIT_WORD_NEXT:CUI_EDIT_GRAPHEME_NEXT,shift);
        else if (key==XK_Home) cui_edit_move(u->edit,CUI_EDIT_LINE_START,shift);
        else if (key==XK_End) cui_edit_move(u->edit,CUI_EDIT_LINE_END,shift);
        else if (key==XK_Up&&a->field==SEARCH) model_move_cursor(a,-1,shift);
        else if (key==XK_Down&&a->field==SEARCH) model_move_cursor(a,1,shift);
        else if (ctrl&&(key==XK_a||key==XK_A)) cui_edit_select(u->edit,0,strlen(a->edit));
        else if (ctrl&&(key==XK_z||key==XK_Z)) { if (shift) cui_edit_redo(u->edit); else cui_edit_undo(u->edit); }
        else if (ctrl&&(key==XK_v||key==XK_V)) host_text_paste(a->host);
        else if (ctrl&&(key==XK_c||key==XK_C||key==XK_x||key==XK_X)) {
            GPtrArray *paths=g_ptr_array_new_with_free_func(g_free);
            if (s.anchor!=s.cursor) {
                size_t left=MIN(s.anchor,s.cursor), right=MAX(s.anchor,s.cursor);
                g_ptr_array_add(paths,g_strndup(a->edit+left,right-left));
                host_copy(a->host,paths,FALSE,TRUE);
                if (key==XK_x||key==XK_X) cui_edit_backspace(u->edit);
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
        app_open(a,model_cursor(a),TRUE);
        break;
    default: return FALSE;
    }
    return TRUE;
}
