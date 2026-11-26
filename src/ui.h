#ifndef DIRLANE_UI_H
#define DIRLANE_UI_H
#include "dirlane.h"
#include "cui.h"
#include "cui_edit.h"
#include "cui_icon.h"
#include "icons.h"
#include <cairo.h>
#include <pango/pangocairo.h>

typedef struct {
    cui_context *cui;
    PangoLayout *layout;
    PangoFontDescription *font, *mono;
    cui_color colors[COLOR_COUNT];
    cui_icon_state icons[ICON_TOTAL];
    GHashTable *images;
} Renderer;

gboolean renderer_init(Renderer *, const Settings *, const cui_color *);
void renderer_clear(Renderer *);
void renderer_draw(Renderer *, cairo_surface_t *, cui_draw_list);
float renderer_measure(Renderer *, const char *, float, gboolean);
char *renderer_ellipsize(Renderer *, const char *, float, gboolean, float);
void renderer_text_position(Renderer *, const char *, float, int, int *, int *);
int renderer_hit_text(Renderer *, const char *, float, int);
void renderer_icon(Renderer *, cui_id, int, cui_color, float);
void renderer_image(Renderer *, cui_id, const unsigned char *, int, int, int, int);
Ui *ui_new(App *, const cui_color *);
void ui_free(Ui *);
void ui_draw(Ui *, cairo_surface_t *, int, int);
gboolean ui_key(Ui *, unsigned long, unsigned, const char *, int);
void ui_pointer(Ui *, int, int, unsigned, gboolean, unsigned, unsigned long);
void ui_motion(Ui *, int, int, unsigned);
void ui_leave(Ui *);
int ui_cursor(Ui *);
void ui_paste_text(Ui *, const char *);
gboolean ui_drop(Ui *, GPtrArray *, int, int, gboolean);
gboolean ui_drop_available(Ui *, int, int);
gboolean ui_dragging(Ui *);
gboolean ui_menu_active(Ui *);
void ui_drag_ended(Ui *);
#endif
