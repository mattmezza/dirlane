#define DIRLANE_ICON_SVG
#include "ui.h"

#include <math.h>
#include <string.h>

static void layout(Renderer *r, cui_str value, float size, cui_text_style style)
{
    PangoFontDescription *font = style.monospace ? r->mono : r->font;
    pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
    pango_font_description_set_weight(font, style.weight == CUI_TEXT_WEIGHT_BOLD ?
                                            PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(r->layout, font);
    pango_layout_set_text(r->layout, value.data ? value.data : "", (int)value.length);
}

static cui_size measure(void *user, cui_str text, float size, cui_text_style style)
{
    Renderer *r = user;
    layout(r, text, size, style);
    int w, h;
    pango_layout_get_size(r->layout, &w, &h);
    return (cui_size){w / (float)PANGO_SCALE, h / (float)PANGO_SCALE};
}

gboolean renderer_init(Renderer *r, const Settings *s, const cui_color *colors)
{
    memcpy(r->colors, colors, sizeof r->colors);
    r->scale = 1;
    PangoContext *context = pango_font_map_create_context(pango_cairo_font_map_get_default());
    pango_context_set_round_glyph_positions(context, TRUE);
    r->layout = pango_layout_new(context);
    g_object_unref(context);
    pango_layout_set_single_paragraph_mode(r->layout, TRUE);
    r->font = pango_font_description_from_string(s->font);
    r->mono = pango_font_description_from_string(s->mono);
    r->images = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)cairo_surface_destroy);
    r->cui = cui_create((cui_config){.width = s->width, .height = s->height, .max_elements = 12000,
                       .frame_bytes = 2 * 1024 * 1024, .measure_styled = measure, .measure_user = r});
    return r->cui != NULL;
}

void renderer_set_scale(Renderer *r, double scale)
{
    if (r->scale == scale) return;
    r->scale = scale;
    PangoMatrix matrix = PANGO_MATRIX_INIT;
    pango_matrix_scale(&matrix, scale, scale);
    pango_context_set_matrix(pango_layout_get_context(r->layout), &matrix);
    pango_layout_context_changed(r->layout);
    g_hash_table_remove_all(r->images);
}

void renderer_clear(Renderer *r)
{
    if (r->cui) cui_destroy(r->cui);
    pango_font_description_free(r->font);
    pango_font_description_free(r->mono);
    g_object_unref(r->layout);
    g_hash_table_unref(r->images);
    for (int i = 0; i < ICON_TOTAL; ++i) cui_icon_state_destroy(&r->icons[i]);
}

float renderer_measure(Renderer *r, const char *text, float size, gboolean mono)
{
    return measure(r, cui_string(text), size, (cui_text_style){.monospace = mono}).width;
}

char *renderer_ellipsize(Renderer *r, const char *text, float size, gboolean mono, float limit)
{
    if (!text || limit < 5) return g_strdup("");
    if (renderer_measure(r, text, size, mono) <= limit) return g_strdup(text);
    limit -= renderer_measure(r, "…", size, mono);
    if (limit <= 0) return g_strdup("");
    size_t length = strlen(text), lo = 0, hi = length;
    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;
        while (mid > lo && ((unsigned char)text[mid] & 0xc0) == 0x80) --mid;
        if (mid == lo) mid = g_utf8_next_char(text + lo) - text;
        if (mid >= hi || mid > length) break;
        if (measure(r, (cui_str){text, mid}, size, (cui_text_style){.monospace = mono}).width <= limit)
            lo = mid;
        else
            hi = mid;
    }
    char *head = g_strndup(text, lo);
    char *result = g_strconcat(head, "…", NULL);
    g_free(head);
    return result;
}

void renderer_text_position(Renderer *r, const char *text, float size, int index, int *x, int *height)
{
    layout(r, cui_string(text), size, (cui_text_style){0});
    PangoRectangle strong;
    pango_layout_get_cursor_pos(r->layout, index, &strong, NULL);
    *x = strong.x / PANGO_SCALE;
    *height = strong.height / PANGO_SCALE;
}

int renderer_hit_text(Renderer *r, const char *text, float size, int x)
{
    layout(r, cui_string(text), size, (cui_text_style){0});
    int index, trailing;
    pango_layout_xy_to_index(r->layout, x * PANGO_SCALE, 0, &index, &trailing);
    const char *p = text + index;
    while (trailing-- && *p) p = g_utf8_next_char(p);
    return p - text;
}

static cui_bitmap icon_bitmap(Renderer *r, int icon, float size)
{
    if (icon < 0 || icon >= ICON_TOTAL) return (cui_bitmap){0};
    cui_icon_state *state = &r->icons[icon];
    if (!state->internal) {
        cui_icon_state_init(state);
        cui_icon_set_limits(state, (cui_icon_limits){.max_versions = 128, .max_cache_bytes = 8 * 1024 * 1024});
        cui_icon_set_data(state, cui_string(icon_svg[icon]));
    }
    float pixels = ceil(size * r->scale);
    if (cui_icon_prepare(state, pixels, pixels, cui_icon_identity()) != CUI_ICON_OK) return (cui_bitmap){0};
    return cui_icon_state_bitmap(state);
}

void renderer_icon(Renderer *r, cui_id id, int icon, cui_color color, float size)
{
    cui_bitmap bitmap = icon_bitmap(r, icon, size);
    if (!bitmap.pixels) return;
    cui_paint_bitmap(r->cui, id, (cui_bitmap_paint){
        .bitmap = bitmap, .opacity = 1,
        .custom_tint = TRUE, .tint = color,
    }, (cui_box){.width = size, .height = size});
}

void renderer_image(Renderer *r, cui_id id, const unsigned char *rgba, int w, int h, int dw, int dh)
{
    cui_paint_bitmap(r->cui, id, (cui_bitmap_paint){
        .bitmap = {rgba, w, h, (size_t)w * 4, 1}, .opacity = 1,
    }, (cui_box){.width = dw, .height = dh});
}

static void source(cairo_t *cr, cui_color c)
{
    cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0);
}

static void rounded(cairo_t *cr, cui_rect b, double radius)
{
    double r = CLAMP(radius, 0, MAX(0, MIN(b.w,b.h) / 2));
    if (!r) {
        cairo_rectangle(cr, b.x, b.y, b.w, b.h);
        return;
    }
    double x = b.x, y = b.y, w = b.w, h = b.h;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x+w-r, y+r, r, -G_PI_2, 0);
    cairo_arc(cr, x+w-r, y+h-r, r, 0, G_PI_2);
    cairo_arc(cr, x+r, y+h-r, r, G_PI_2, G_PI);
    cairo_arc(cr, x+r, y+r, r, G_PI, 3*G_PI_2);
    cairo_close_path(cr);
}

static cairo_surface_t *pixels(Renderer *r, cui_bitmap source, gboolean mask)
{
    cairo_surface_t *surface = g_hash_table_lookup(r->images, source.pixels);
    if (surface) return surface;
    surface = cairo_image_surface_create(mask ? CAIRO_FORMAT_A8 : CAIRO_FORMAT_ARGB32, source.width, source.height);
    cairo_surface_flush(surface);
    unsigned char *out = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    for (unsigned y = 0; y < source.height; ++y) {
        const unsigned char *row = source.pixels + source.stride * y;
        unsigned char *target = out + stride * y;
        for (unsigned x = 0; x < source.width; ++x) {
            unsigned a = row[x*4+3];
            if (mask) target[x] = a;
            else {
                uint32_t argb = (a << 24) | (row[x*4] * a / 255 << 16) |
                                (row[x*4+1] * a / 255 << 8) | row[x*4+2] * a / 255;
                memcpy(target + x*4, &argb, sizeof argb);
            }
        }
    }
    cairo_surface_mark_dirty(surface);
    g_hash_table_insert(r->images, (void *)source.pixels, surface);
    return surface;
}

static void draw_image(Renderer *r, cairo_t *cr, const cui_draw_command *cmd)
{
    cui_bitmap bitmap = cmd->bitmap.bitmap;
    cui_rect d = cmd->bounds;
    if (d.w <= 0 || d.h <= 0 || !bitmap.width || !bitmap.height) return;
    cairo_surface_t *surface = pixels(r, bitmap, cmd->bitmap.custom_tint);
    cairo_save(cr);
    cairo_rectangle(cr, d.x, d.y, d.w, d.h);
    cairo_clip(cr);
    cairo_translate(cr, floor(d.x), floor(d.y));
    cairo_scale(cr, d.w / bitmap.width, d.h / bitmap.height);
    if (cmd->bitmap.custom_tint) {
        source(cr, cmd->bitmap.tint);
        cairo_mask_surface(cr, surface, 0, 0);
    } else {
        cairo_set_source_surface(cr, surface, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
        cairo_paint_with_alpha(cr, cmd->bitmap.opacity);
    }
    cairo_restore(cr);
}

static void card_text(Renderer *r, cairo_t *cr, const char *text, int x, int center,
                      int size, cui_color color, gboolean bold)
{
    layout(r, cui_string(text), size, (cui_text_style){.weight = bold ? CUI_TEXT_WEIGHT_BOLD : 0});
    int height;
    pango_layout_get_pixel_size(r->layout, NULL, &height);
    source(cr, color);
    cairo_move_to(cr, x, center - height / 2);
    pango_cairo_show_layout(cr, r->layout);
}

void renderer_drag_card(Renderer *r, cairo_surface_t *target, const char *name, int icon,
                        cui_color tint, cui_bitmap thumbnail, guint count, gboolean copy)
{
    cairo_t *cr = cairo_create(target);
    cairo_scale(cr, r->scale, r->scale);
    source(cr, r->colors[BG]);
    cairo_paint(cr);
    for (int i = MIN(DRAG_STACK_DEPTH,count-1); i >= 0; --i) {
        double pos = i * DRAG_STACK_OFFSET + .5;
        rounded(cr, (cui_rect){pos,pos,DRAG_CARD_WIDTH-1,DRAG_CARD_HEIGHT-1}, 7);
        source(cr, r->colors[SURFACE]);
        cairo_fill_preserve(cr);
        source(cr, r->colors[LINE]);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
    if (thumbnail.pixels) {
        double scale = 33.0 / MAX(thumbnail.width, thumbnail.height);
        int w = MAX(1, round(thumbnail.width * scale)), h = MAX(1, round(thumbnail.height * scale));
        draw_image(r, cr, &(cui_draw_command){.bounds = {9+(33-w)/2, (50-h)/2, w, h},
            .bitmap = {.bitmap = thumbnail, .opacity = .72}});
    } else {
        cui_bitmap bitmap = icon_bitmap(r, icon, 28);
        draw_image(r, cr, &(cui_draw_command){.bounds = {11, 11, 28, 28},
            .bitmap = {.bitmap = bitmap, .custom_tint = TRUE, .tint = tint}});
    }
    int label_width = 156;
    if (count > 1) {
        char number[16];
        g_snprintf(number, sizeof number, "%u", count);
        int badge = MAX(22, (int)ceil(renderer_measure(r, number, 12, FALSE)) + 12);
        int x = 211 - badge;
        rounded(cr, (cui_rect){x,14,badge,22}, 8);
        source(cr, r->colors[ACCENT]);
        cairo_fill(cr);
        card_text(r, cr, number, x + (badge - renderer_measure(r,number,12,FALSE))/2, 25, 12,
                  r->colors[ON_ACCENT], TRUE);
        label_width = x - 56;
    }
    g_autofree char *short_name = renderer_ellipsize(r, name, 13, FALSE, label_width);
    card_text(r, cr, short_name, 50, 16, 13, r->colors[MUTED], FALSE);
    cui_color action_color = r->colors[copy ? ACCENT : TEXT];
    cui_bitmap action_icon = icon_bitmap(r, copy ? I_DOCUMENT_DUPLICATE : I_ARROW_DOWN_TRAY, 14);
    draw_image(r, cr, &(cui_draw_command){.bounds = {50, 27, 14, 14},
        .bitmap = {.bitmap = action_icon, .custom_tint = TRUE, .tint = action_color}});
    card_text(r, cr, copy ? "Copy" : "Move", 69, 34, 11, action_color, TRUE);
    cairo_destroy(cr);
    cairo_surface_flush(target);
}

void renderer_draw(Renderer *r, cairo_surface_t *target, cui_draw_list list)
{
    cairo_t *cr = cairo_create(target);
    cairo_scale(cr, r->scale, r->scale);
    source(cr, r->colors[BG]);
    cairo_paint(cr);
    unsigned clips = 0;
    for (size_t i = 0; i < list.count; ++i) {
        const cui_draw_command *cmd = &list.commands[i];
        cui_rect b = cmd->bounds;
        switch (cmd->type) {
        case CUI_DRAW_RECT:
            rounded(cr, b, cmd->radius);
            source(cr, cmd->color);
            cairo_fill(cr);
            break;
        case CUI_DRAW_BORDER: {
            float width = cmd->border_edges.top;
            b.x += width / 2; b.y += width / 2; b.w -= width; b.h -= width;
            if (b.w <= 0 || b.h <= 0 || width <= 0) break;
            rounded(cr, b, cmd->radius - width / 2);
            source(cr, cmd->color);
            cairo_set_line_width(cr, width);
            cairo_stroke(cr);
            break;
        }
        case CUI_DRAW_TEXT: {
            layout(r, cmd->text, cmd->font_size, cmd->text_style);
            int height;
            pango_layout_get_size(r->layout, NULL, &height);
            cairo_move_to(cr, round(b.x), round(b.y + (b.h - height / (double)PANGO_SCALE) / 2));
            source(cr, cmd->color);
            pango_cairo_show_layout(cr, r->layout);
            break;
        }
        case CUI_DRAW_IMAGE: draw_image(r, cr, cmd); break;
        case CUI_DRAW_CLIP_PUSH:
            cairo_save(cr);
            cairo_rectangle(cr, b.x, b.y, b.w, b.h);
            cairo_clip(cr);
            ++clips;
            break;
        case CUI_DRAW_CLIP_POP:
            if (clips) {
                cairo_restore(cr);
                --clips;
            }
            break;
        default: break;
        }
    }
    cairo_destroy(cr);
    cairo_surface_flush(target);
}
