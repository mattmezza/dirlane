#ifndef DIRLANE_UI_H
#define DIRLANE_UI_H
#include "dirlane.h"
#include "cui.h"
#include "cui_edit.h"
#include "cui_icon.h"
#include "icons.h"
#include <cairo.h>
#include <pango/pangocairo.h>

enum { DRAG_CARD_WIDTH = 220, DRAG_CARD_HEIGHT = 50, DRAG_STACK_OFFSET = 5, DRAG_STACK_DEPTH = 2 };

typedef struct {
    cui_context *cui;
    PangoLayout *layout;
    PangoFontDescription *font, *mono;
    double scale;
    cui_color colors[COLOR_COUNT];
    cui_icon_state icons[ICON_TOTAL];
    GHashTable *images;
} Renderer;

gboolean renderer_init(Renderer *, const Settings *, const cui_color *);
void renderer_set_scale(Renderer *, double);
void renderer_clear(Renderer *);
void renderer_draw(Renderer *, cairo_surface_t *, cui_draw_list);
float renderer_measure(Renderer *, const char *, float, gboolean);
char *renderer_ellipsize(Renderer *, const char *, float, gboolean, float);
void renderer_text_position(Renderer *, const char *, float, int, int *, int *);
int renderer_hit_text(Renderer *, const char *, float, int);
void renderer_icon(Renderer *, cui_id, int, cui_color, float);
void renderer_image(Renderer *, cui_id, const unsigned char *, int, int, int, int);
void renderer_drag_card(Renderer *, cairo_surface_t *, const char *, int, cui_color, cui_bitmap, guint, gboolean);
Ui *ui_new(App *, const cui_color *);
void ui_free(Ui *);
void ui_set_scale(Ui *, double);
void ui_draw(Ui *, cairo_surface_t *, int, int);
gboolean ui_key(Ui *, unsigned long, unsigned, const char *, int);
void ui_pointer(Ui *, int, int, unsigned, gboolean, unsigned, unsigned long);
void ui_motion(Ui *, int, int, unsigned);
void ui_leave(Ui *);
int ui_cursor(Ui *);
void ui_paste_text(Ui *, const char *);
#define UI_DROP_FAVORITES "favorites:"
char *ui_drop_target(Ui *, int, int);
gboolean ui_drop(Ui *, GPtrArray *, const char *, gboolean);
void ui_drop_motion(Ui *, int, int, const GPtrArray *);
void ui_drop_tick(Ui *, gint64);
void ui_drop_leave(Ui *);
void ui_drag_preview(Ui *, cairo_surface_t *, const Entry *, guint, gboolean);
gboolean ui_menu_active(Ui *);
void ui_drag_ended(Ui *);
#endif
