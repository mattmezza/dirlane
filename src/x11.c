#include "dirlane.h"
#include "ipc.h"
#include "ui.h"

#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/extensions/shape.h>
#include <X11/keysym.h>
#include <cairo-xlib.h>
#include <fontconfig/fontconfig.h>
#include <glib-unix.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef DIRLANE_DATA_DIR
#define DIRLANE_DATA_DIR "/usr/local/share/dirlane"
#endif
#define MAX_SELECTION (8u * 1024u * 1024u)
#define CHUNK 65536

enum {
    WM_PROTOCOLS, WM_DELETE, NET_NAME, NET_TYPE, NET_DIALOG, NET_STATE, NET_MODAL, NET_ACTIVE,
    CLIPBOARD, UTF8, TARGETS, TEXT_PLAIN, URI, GNOME, INCR, CLIP_DATA, XDND_DATA,
    AWARE, ENTER, POSITION, STATUS, LEAVE, DROP, FINISHED, XDND_SELECTION, XDND_TYPE_LIST,
    COPY_ACTION, MOVE_ACTION, XDND_PROXY, DIRLANE_WINDOW, MANAGER, XSETTINGS_SETTINGS, ATOM_COUNT
};
static const char *const atom_names[] = {
    "WM_PROTOCOLS", "WM_DELETE_WINDOW", "_NET_WM_NAME", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DIALOG",
    "_NET_WM_STATE", "_NET_WM_STATE_MODAL", "_NET_ACTIVE_WINDOW", "CLIPBOARD", "UTF8_STRING",
    "TARGETS", "text/plain;charset=utf-8", "text/uri-list", "x-special/gnome-copied-files",
    "INCR", "_DIRLANE_CLIPBOARD", "_DIRLANE_DROP", "XdndAware", "XdndEnter", "XdndPosition",
    "XdndStatus", "XdndLeave", "XdndDrop", "XdndFinished", "XdndSelection", "XdndTypeList",
    "XdndActionCopy", "XdndActionMove", "XdndProxy", "_DIRLANE_WINDOW", "MANAGER", "_XSETTINGS_SETTINGS",
};

typedef struct {
    KeySym key;
    unsigned modifiers;
    Action action;
} Binding;

typedef struct {
    Window window;
    Atom property, type;
    GBytes *bytes;
    gsize sent;
    gint64 expires;
} Outgoing;

typedef struct {
    Atom type, property;
    GByteArray *bytes;
    gboolean text, drop;
    gint64 expires;
} Incoming;

typedef struct {
    int x, y;
    Atom action;
} DragPosition;

struct Host {
    App *app;
    Display *dpy;
    Window root, window, parent, drag_target, drag_peer, drag_preview, drop_source;
    Window settings_window;
    Pixmap drag_cards[2];
    int screen, width, height, cursor;
    int preview_width, preview_height;
    double scale;
    Atom settings_selection;
    Atom a[ATOM_COUNT];
    Cursor cursors[3];
    Cursor grabbing;
    XIM im;
    XIC ic;
    cairo_surface_t *window_surface, *back;
    GArray *bindings;
    GPtrArray *outgoing;
    GBytes *clipboard_text, *clipboard_uri, *clipboard_gnome, *drag_data;
    GPtrArray *drag_paths;
    char *drop_to;
    DragPosition drag_position, drag_sent;
    Atom drag_accepted;
    Incoming receive;
    Ipc ipc;
    guint events, ipc_source, ticker, sigterm, sigint;
    Time time, drag_release_time;
    gint64 drag_expires, drag_retry_at, drop_expires, frame_at, next_ipc_attempt;
    int drop_x, drop_y;
    gboolean drop_ok, drop_move, drag_ok, drag_pending, drag_dropped, inside, mapped, text_paste, ipc_enabled;
    gboolean drag_retried, drag_copy_requested, drag_copy_fallback, drag_preview_copy;
};

static void redraw(Host *);

static int tolerate_window_errors(Display *d, XErrorEvent *event)
{
    if (event->error_code != BadWindow && event->error_code != BadMatch && event->error_code != BadDrawable) {
        char error[128];
        XGetErrorText(d,event->error_code,error,sizeof error);
        g_printerr("dirlane: X11 %s (request %u)\n",error,event->request_code);
    }
    return 0;
}

static const char *resource(XrmDatabase db, const char *key)
{
    XrmValue value;
    char *type;
    return db&&XrmGetResource(db,key,key,&type,&value)&&value.addr?value.addr:NULL;
}

static void apply_resource(char **dest, const char *value)
{
    if (!value || !*value) return;
    g_free(*dest);
    *dest=g_strdup(value);
}

static int resource_size(const char *value, int def, int max)
{
    char *end=NULL;
    long n=value?strtol(value,&end,10):-1;
    return end&&!*end&&n>=0&&n<=max?(int)n:def;
}

static XrmDatabase resources(Host *h)
{
    Atom type;
    int format;
    unsigned long length, tail;
    unsigned char *bytes=NULL;
    XrmDatabase db=NULL;
    if (XGetWindowProperty(h->dpy,h->root,XA_RESOURCE_MANAGER,0,524288,False,XA_STRING,
                           &type,&format,&length,&tail,&bytes)==Success&&format==8&&bytes&&!tail)
        db=XrmGetStringDatabase((const char *)bytes);
    if (bytes) XFree(bytes);
    return db;
}

static void host_theme(XrmDatabase db, Settings *s)
{
    static const char *const inherited[]={"mwm.normbg",NULL,NULL,"mwm.normfg","mwm.normborder",NULL,
                                           "mwm.selbg","mwm.selfg","mwm.urgbg"};
    for (int i=0;i<COLOR_COUNT;++i) {
        if (g_key_file_has_key(s->ini,"theme",color_names[i],NULL)) continue;
        char key[64];
        g_snprintf(key,sizeof key,"dirlane.%s",color_names[i]);
        const char *value=resource(db,key);
        if (!value&&inherited[i]) value=resource(db,inherited[i]);
        apply_resource(&s->colors[i],value);
    }
    if (!g_key_file_has_key(s->ini,"theme","font",NULL)) apply_resource(&s->font,resource(db,"dirlane.font"));
    if (!g_key_file_has_key(s->ini,"theme","mono-font",NULL)) apply_resource(&s->mono,resource(db,"dirlane.monoFont"));
    if (!g_key_file_has_key(s->ini,"theme","font-size",NULL)) s->font_size=MAX(9,resource_size(resource(db,"dirlane.fontSize"),s->font_size,32));
    if (!g_key_file_has_key(s->ini,"theme","mono-size",NULL)) s->mono_size=MAX(9,resource_size(resource(db,"dirlane.monoSize"),s->mono_size,30));
    if (!g_key_file_has_key(s->ini,"theme","corner-radius",NULL)) {
        const char *value=resource(db,"dirlane.cornerRadius");
        if (!value) value=resource(db,"mwm.segradius");
        s->radius=resource_size(value,s->radius,30);
    }
}

static guint32 settings_word(const unsigned char *data, gboolean little)
{
    guint32 value;
    memcpy(&value,data,sizeof value);
    return little?GUINT32_FROM_LE(value):GUINT32_FROM_BE(value);
}

static double parse_settings_dpi(const unsigned char *data, gsize size)
{
    if (size<12 || (data[0]!=LSBFirst && data[0]!=MSBFirst)) return 0;
    gboolean little=data[0]==LSBFirst;
    guint32 count=settings_word(data+8,little);
    gsize offset=12;
    for (guint32 i=0;i<count;++i) {
        if (size-offset<4) break;
        const unsigned char *header=data+offset;
        guint length=little?header[2]+256u*header[3]:256u*header[2]+header[3];
        const unsigned char *name=header+4;
        /* Each name is padded to four bytes and followed by a change serial. */
        gsize value_at=offset+4+((length+3)&~3u)+4;
        if (value_at>size || size-value_at<4) break;
        switch (header[0]) {
        case 0:
            if (length==sizeof "Xft/DPI"-1 && !memcmp(name,"Xft/DPI",length))
                return (gint32)settings_word(data+value_at,little)/1024.0;
            offset=value_at+4;
            break;
        case 1: {
            guint32 bytes=settings_word(data+value_at,little);
            if (bytes>size-value_at-4) return 0;
            offset=value_at+4+(((gsize)bytes+3)&~(gsize)3);
            if (offset>size) return 0;
            break;
        }
        case 2:
            if (size-value_at<8) return 0;
            offset=value_at+8;
            break;
        default: return 0;
        }
    }
    return 0;
}

static double settings_dpi(Host *h)
{
    if (!h->settings_window) return 0;
    Atom type, property=h->a[XSETTINGS_SETTINGS];
    int format;
    unsigned long length, tail;
    unsigned char *bytes=NULL;
    double dpi=0;
    if (XGetWindowProperty(h->dpy,h->settings_window,property,0,65536,False,property,
                           &type,&format,&length,&tail,&bytes)==Success&&format==8&&bytes&&!tail)
        dpi=parse_settings_dpi(bytes,length);
    if (bytes) XFree(bytes);
    return dpi;
}

static void watch_settings(Host *h)
{
    XGrabServer(h->dpy);
    Window owner=XGetSelectionOwner(h->dpy,h->settings_selection);
    if (owner && owner!=h->settings_window)
        XSelectInput(h->dpy,owner,StructureNotifyMask|PropertyChangeMask);
    h->settings_window=owner;
    XUngrabServer(h->dpy);
}

static gboolean valid_dpi(double dpi)
{
    return dpi>=48 && dpi<=768;
}

static double display_scale(Host *h, XrmDatabase db)
{
    double dpi=settings_dpi(h);
    if (!valid_dpi(dpi)) {
        const char *value=resource(db,"Xft.dpi");
        if (value) {
            char *end;
            dpi=g_ascii_strtod(value,&end);
            while (g_ascii_isspace(*end)) ++end;
            if (*end) dpi=0;
        }
    }
    if (!valid_dpi(dpi)) {
        int mm=DisplayHeightMM(h->dpy,h->screen);
        dpi=mm>0?round(DisplayHeight(h->dpy,h->screen)*25.4/mm):0;
    }
    return valid_dpi(dpi)?dpi/96:1;
}

static int physical(Host *h, int logical)
{
    return lround(logical*h->scale);
}

static int logical(Host *h, int pixels)
{
    return floor(pixels/h->scale);
}

static cui_color parse_color(Host *h, const char *value, int color)
{
    XColor parsed;
    Colormap map=DefaultColormap(h->dpy,h->screen);
    if (!XParseColor(h->dpy,map,value,&parsed))
        XParseColor(h->dpy,map,color_defaults[color],&parsed);
    return (cui_color){parsed.red>>8,parsed.green>>8,parsed.blue>>8,255};
}

static void add_font(const char *file)
{
    char *user=app_path("XDG_DATA_HOME",".local/share",file);
    char *system=g_build_filename(DIRLANE_DATA_DIR,file,NULL);
    if (g_file_test(user,G_FILE_TEST_IS_REGULAR))
        FcConfigAppFontAddFile(NULL,(const FcChar8 *)user);
    else if (g_file_test(system,G_FILE_TEST_IS_REGULAR))
        FcConfigAppFontAddFile(NULL,(const FcChar8 *)system);
    g_free(user);g_free(system);
}

static void bindings(Host *h)
{
    h->bindings=g_array_new(FALSE,FALSE,sizeof(Binding));
    for (int i=0;i<ACT_COUNT;++i) {
        char **binding=g_strsplit(h->app->config.keys[i],";",-1);
        for (char **b=binding;*b;++b) {
            char **parts=g_strsplit(g_strstrip(*b),"+",-1);
            Binding row={.action=i};
            for (char **p=parts;*p;++p) {
                g_strstrip(*p);
                if (!g_ascii_strcasecmp(*p,"ctrl")) row.modifiers|=ControlMask;
                else if (!g_ascii_strcasecmp(*p,"shift")) row.modifiers|=ShiftMask;
                else if (!g_ascii_strcasecmp(*p,"alt")) row.modifiers|=Mod1Mask;
                else if (!g_ascii_strcasecmp(*p,"super")) row.modifiers|=Mod4Mask;
                else row.key=XStringToKeysym(*p);
            }
            if (row.key!=NoSymbol) g_array_append_val(h->bindings,row);
            g_strfreev(parts);
        }
        g_strfreev(binding);
    }
}

static void send_client_to(Host *h, Window peer, Window dest, Atom type,
                           long one, long two, long three, long four)
{
    if (!dest) return;
    XEvent event={.xclient={.type=ClientMessage,.window=dest,.message_type=type,.format=32,
                  .data.l={h->window,one,two,three,four}}};
    XSendEvent(h->dpy,peer,False,NoEventMask,&event);
    XFlush(h->dpy);
}

static void send_client(Host *h, Window dest, Atom type, long one, long two, long three, long four)
{
    send_client_to(h,dest,dest,type,one,two,three,four);
}

static GBytes *uri_data(const GPtrArray *paths, const char *prefix, const char *separator)
{
    GString *out=g_string_new(prefix);
    for (guint i=0;i<paths->len;++i) {
        char *uri=g_filename_to_uri(paths->pdata[i],NULL,NULL);
        if (uri) {
            g_string_append(out,uri);
            g_string_append(out,separator);
        }
        g_free(uri);
    }
    return g_string_free_to_bytes(out);
}

void host_copy(Host *h, const GPtrArray *paths, gboolean cut, gboolean text_only)
{
    if (!h || !paths->len) return;
    g_clear_pointer(&h->clipboard_text,g_bytes_unref);
    g_clear_pointer(&h->clipboard_uri,g_bytes_unref);
    g_clear_pointer(&h->clipboard_gnome,g_bytes_unref);
    GString *text=g_string_new(NULL);
    for (guint i=0;i<paths->len;++i) {
        char *item=display_name(paths->pdata[i]);
        if (i) g_string_append_c(text,'\n');
        g_string_append(text,item);
        g_free(item);
    }
    h->clipboard_text=g_string_free_to_bytes(text);
    if (!text_only) {
        h->clipboard_uri=uri_data(paths,"","\r\n");
        h->clipboard_gnome=uri_data(paths,cut?"cut\n":"copy\n","\n");
    }
    XSetSelectionOwner(h->dpy,h->a[CLIPBOARD],h->window,h->time);
    if (text_only) XSetSelectionOwner(h->dpy,XA_PRIMARY,h->window,h->time);
    XFlush(h->dpy);
    if (h->app->field==NORMAL) model_notice(h->app,cut?"Cut · %u %s":"Copied · %u %s",paths->len,paths->len==1?"item":"items");
}

static void convert(Host *h, Atom selection, Atom target, Atom property)
{
    XConvertSelection(h->dpy,selection,target,property,h->window,h->time);
    XFlush(h->dpy);
}

void host_paste(Host *h)
{
    if (!h) return;
    h->text_paste=FALSE;
    convert(h,h->a[CLIPBOARD],h->a[GNOME],h->a[CLIP_DATA]);
}

void host_text_paste(Host *h)
{
    if (!h) return;
    h->text_paste=TRUE;
    convert(h,h->a[CLIPBOARD],h->a[UTF8],h->a[CLIP_DATA]);
}

static void outgoing_free(gpointer data)
{
    Outgoing *send=data;
    g_bytes_unref(send->bytes);
    g_free(send);
}

static void selection_request(Host *h, XSelectionRequestEvent *req)
{
    gboolean drag=req->selection==h->a[XDND_SELECTION];
    Atom property=req->property?req->property:req->target;
    Atom result=None;
    GBytes *data=NULL,*converted=NULL;
    if (req->target==h->a[TARGETS]) {
        Atom list[6]={h->a[TARGETS]};
        int n=1;
        if (drag&&h->drag_data) list[n++]=h->a[URI];
        if (!drag&&h->clipboard_text) {
            list[n++]=h->a[UTF8]; list[n++]=XA_STRING; list[n++]=h->a[TEXT_PLAIN];
            if (req->selection==h->a[CLIPBOARD] && h->clipboard_uri) {
                list[n++]=h->a[URI]; list[n++]=h->a[GNOME];
            }
        }
        XChangeProperty(h->dpy,req->requestor,property,XA_ATOM,32,PropModeReplace,(unsigned char *)list,n);
        result=property;
    } else if (drag && req->target==h->a[URI]) data=h->drag_data;
    else if (req->target==h->a[URI]) data=h->clipboard_uri;
    else if (req->target==h->a[GNOME]) data=h->clipboard_gnome;
    else if (req->target==h->a[UTF8]||req->target==h->a[TEXT_PLAIN]) data=h->clipboard_text;
    else if (req->target==XA_STRING&&h->clipboard_text) {
        gsize size,n;
        const char *text=g_bytes_get_data(h->clipboard_text,&size);
        char *latin=g_convert_with_fallback(text,size,"ISO-8859-1","UTF-8","?",NULL,&n,NULL);
        if (latin) converted=data=g_bytes_new_take(latin,n);
    }
    if (data) {
        gsize size;
        const unsigned char *bytes=g_bytes_get_data(data,&size);
        if (size>CHUNK && size<=MAX_SELECTION) {
            Outgoing *send=g_new(Outgoing,1);
            *send=(Outgoing){req->requestor,property,req->target,g_bytes_ref(data),0,g_get_monotonic_time()+5000000};
            g_ptr_array_add(h->outgoing,send);
            XSelectInput(h->dpy,req->requestor,req->requestor==h->window?ExposureMask|StructureNotifyMask|
                         KeyPressMask|ButtonPressMask|ButtonReleaseMask|PointerMotionMask|LeaveWindowMask|
                         EnterWindowMask|FocusChangeMask|PropertyChangeMask:PropertyChangeMask);
            unsigned long n=size;
            XChangeProperty(h->dpy,req->requestor,property,h->a[INCR],32,PropModeReplace,(unsigned char *)&n,1);
            result=property;
        } else if (size<=CHUNK) {
            XChangeProperty(h->dpy,req->requestor,property,req->target,8,PropModeReplace,bytes,size);
            result=property;
        }
    }
    XEvent event={.xselection={.type=SelectionNotify,.requestor=req->requestor,.selection=req->selection,
                               .target=req->target,.property=result,.time=req->time}};
    XSendEvent(h->dpy,req->requestor,False,NoEventMask,&event);
    XFlush(h->dpy);
    g_clear_pointer(&converted,g_bytes_unref);
}

static GPtrArray *parse_uris(const char *text, Atom type, Host *h, gboolean *move)
{
    GPtrArray *paths=g_ptr_array_new_with_free_func(g_free);
    char **lines=g_strsplit_set(text,"\r\n",-1);
    *move=type==h->a[GNOME]&&!strcmp(lines[0],"cut");
    for (char **p=lines;*p;++p) {
        char *path=NULL;
        if (g_str_has_prefix(*p,"file:")) {
            char *name=NULL;
            path=g_filename_from_uri(*p,&name,NULL);
            if (name&&g_ascii_strcasecmp(name,"localhost")&&g_ascii_strcasecmp(name,g_get_host_name()))
                g_clear_pointer(&path,g_free);
            g_free(name);
        } else if (type==h->a[UTF8] && g_path_is_absolute(*p)) path=g_strdup(*p);
        if (path) g_ptr_array_add(paths,path);
    }
    g_strfreev(lines);
    return paths;
}

static void complete_drop(Host *h, gboolean ok)
{
    send_client(h,h->drop_source,h->a[FINISHED],ok?1:0,ok?h->a[h->drop_move?MOVE_ACTION:COPY_ACTION]:None,0,0);
    h->drop_source=None;
    h->drop_expires=0;
    g_clear_pointer(&h->drop_to,g_free);
    ui_drop_leave(h->app->ui);
}

static void received(Host *h, Atom type, const unsigned char *data, gsize size, gboolean text, gboolean drop)
{
    gboolean ok=FALSE;
    if (!memchr(data,0,size)) {
        char *str=g_strndup((const char *)data,size);
        if (text) {
            if (type==XA_STRING) {
                char *out=g_convert(str,size,"UTF-8","ISO-8859-1",NULL,NULL,NULL);
                if (out) ui_paste_text(h->app->ui,out);
                g_free(out);
            } else ui_paste_text(h->app->ui,str);
        } else {
            gboolean move=FALSE;
            GPtrArray *paths=parse_uris(str,type,h,&move);
            if (drop) ok=ui_drop(h->app->ui,paths,h->drop_to,h->drop_move);
            else if (paths->len) app_paste_paths(h->app,paths,move,NULL);
            else {
                g_ptr_array_unref(paths);
                model_notice(h->app,"The clipboard contains no local files.");
            }
        }
        g_free(str);
    }
    if (drop) complete_drop(h,ok);
}

static void selection_received(Host *h, XSelectionEvent *event)
{
    gboolean drop=event->selection==h->a[XDND_SELECTION];
    if (event->property==None) {
        if (drop) complete_drop(h,FALSE);
        else if (h->text_paste&&event->target==h->a[UTF8])
            convert(h,event->selection,XA_STRING,h->a[CLIP_DATA]);
        else if (!h->text_paste&&event->target==h->a[GNOME])
            convert(h,event->selection,h->a[URI],h->a[CLIP_DATA]);
        else if (!h->text_paste&&event->target==h->a[URI])
            convert(h,event->selection,h->a[UTF8],h->a[CLIP_DATA]);
        return;
    }
    Atom type;
    int format;
    unsigned long size,tail;
    unsigned char *bytes=NULL;
    if (XGetWindowProperty(h->dpy,h->window,event->property,0,MAX_SELECTION/4,True,AnyPropertyType,
                           &type,&format,&size,&tail,&bytes)==Success) {
        if (type==h->a[INCR]) {
            g_clear_pointer(&h->receive.bytes,g_byte_array_unref);
            h->receive=(Incoming){event->target,event->property,g_byte_array_new(),
                                   h->text_paste&&!drop,drop,g_get_monotonic_time()+5000000};
        } else if (bytes&&format==8&&!tail) received(h,type,bytes,size,h->text_paste&&!drop,drop);
        else if (drop) complete_drop(h,FALSE);
    } else if (drop) complete_drop(h,FALSE);
    if (bytes) XFree(bytes);
}

static void property_event(Host *h, XPropertyEvent *ev)
{
    if (ev->state==PropertyDelete) {
        for (guint i=0;i<h->outgoing->len;++i) {
            Outgoing *send=h->outgoing->pdata[i];
            if (send->window!=ev->window||send->property!=ev->atom) continue;
            gsize length=0;
            const unsigned char *data=g_bytes_get_data(send->bytes,&length);
            gsize n=MIN(CHUNK,length-send->sent);
            XChangeProperty(h->dpy,send->window,send->property,send->type,8,PropModeReplace,data+send->sent,n);
            send->sent+=n;
            send->expires=g_get_monotonic_time()+5000000;
            if (!n) g_ptr_array_remove_index_fast(h->outgoing,i);
            XFlush(h->dpy);
            break;
        }
    } else if (ev->window==h->window&&h->receive.bytes&&ev->atom==h->receive.property) {
        Atom type;
        int format;
        unsigned long size,tail;
        unsigned char *bytes=NULL;
        if (XGetWindowProperty(h->dpy,h->window,ev->atom,0,MAX_SELECTION/4,True,AnyPropertyType,
                               &type,&format,&size,&tail,&bytes)!=Success || format!=8 || tail ||
                               size>MAX_SELECTION-h->receive.bytes->len) {
            if (h->receive.drop) complete_drop(h,FALSE);
            g_clear_pointer(&h->receive.bytes,g_byte_array_unref);
        } else if (!size) {
            received(h,h->receive.type,h->receive.bytes->data,h->receive.bytes->len,
                     h->receive.text,h->receive.drop);
            g_clear_pointer(&h->receive.bytes,g_byte_array_unref);
        } else {
            g_byte_array_append(h->receive.bytes,bytes,size);
            h->receive.expires=g_get_monotonic_time()+5000000;
        }
        if (bytes) XFree(bytes);
    }
}

static unsigned long window_property(Host *h, Window window, Atom property, Atom expected)
{
    Atom type;
    int format;
    unsigned long size,tail;
    unsigned char *bytes=NULL;
    unsigned long value=0;
    if (XGetWindowProperty(h->dpy,window,property,0,1,False,expected,&type,&format,
                           &size,&tail,&bytes)==Success && type==expected && format==32 && size && bytes)
        value=*(unsigned long *)bytes;
    if (bytes) XFree(bytes);
    return value;
}

static Window drag_window(Host *h, int xr, int yr, Window *peer, int *result)
{
    Window w=h->root, child=None, target=None;
    int x,y;
    for (unsigned i=0;i<32;++i) {
        Window proxy=window_property(h,w,h->a[XDND_PROXY],XA_WINDOW);
        if (!proxy || window_property(h,proxy,h->a[XDND_PROXY],XA_WINDOW)!=proxy) proxy=w;
        int version=MIN(5,window_property(h,proxy,h->a[AWARE],XA_ATOM));
        if (version>=3) {target=w;*peer=proxy;*result=version;}
        if (!XTranslateCoordinates(h->dpy,h->root,w,xr,yr,&x,&y,&child) || !child || child==w) break;
        w=child;
    }
    return target;
}

static void drag_send(Host *h, Atom type, long one, long two, long three, long four)
{
    if (h->drag_target!=h->window)
        send_client_to(h,h->drag_peer,h->drag_target,type,one,two,three,four);
}

static void drag_position(Host *h, gboolean repeat)
{
    /* Status has no position ID. Keep one position in flight and send the latest after its reply. */
    if (!h->drag_target || h->drag_target==h->window || h->drag_pending) return;
    DragPosition p=h->drag_position, sent=h->drag_sent;
    if (!repeat && p.x==sent.x && p.y==sent.y && p.action==sent.action) return;
    h->drag_sent=p;
    h->drag_retry_at=0;
    h->drag_retried=repeat;
    h->drag_pending=TRUE;
    h->drag_ok=FALSE;
    drag_send(h,h->a[POSITION],0,((unsigned long)(p.x&65535)<<16)|(p.y&65535),h->time,p.action);
}

static int preview_offset(int at, int size, int extent, int gap)
{
    return at+gap+size<=extent || at<gap+size ? at+gap : at-gap-size;
}

static void preview_position(Host *h, int xr, int yr, int *x, int *y)
{
    *x=preview_offset(xr,h->preview_width,DisplayWidth(h->dpy,h->screen),physical(h,16));
    *y=preview_offset(yr,h->preview_height,DisplayHeight(h->dpy,h->screen),physical(h,18));
}

static void preview_action(Host *h)
{
    Atom action=h->drag_accepted?h->drag_accepted:h->drag_position.action;
    gboolean copy=action==h->a[COPY_ACTION];
    if (!h->drag_preview || copy==h->drag_preview_copy) return;
    h->drag_preview_copy=copy;
    XSetWindowBackgroundPixmap(h->dpy,h->drag_preview,h->drag_cards[copy]);
    XClearWindow(h->dpy,h->drag_preview);
}

static gboolean drag_copy_modifier(unsigned state)
{
    return (state&(Mod1Mask|ControlMask))!=0;
}

static void drag_motion(Host *h, int xr, int yr, unsigned state)
{
    if (h->drag_preview) {
        int x,y;
        preview_position(h,xr,yr,&x,&y);
        XMoveWindow(h->dpy,h->drag_preview,x,y);
    }
    Window peer=None;
    int version=0;
    Window target=drag_window(h,xr,yr,&peer,&version);
    gboolean same=target==h->drag_target && peer==h->drag_peer;
    if (!same) {
        if (h->drag_target==h->window) ui_drop_leave(h->app->ui);
        else drag_send(h,h->a[LEAVE],0,0,0,0);
        h->drag_target=target;
        h->drag_peer=peer;
        h->drag_sent=(DragPosition){0};
        h->drag_retry_at=0;
        h->drag_pending=h->drag_ok=FALSE;
        drag_send(h,h->a[ENTER],(long)version<<24,h->a[URI],0,0);
    }
    gboolean copy=drag_copy_modifier(state);
    gboolean action_changed=copy!=h->drag_copy_requested;
    if (!same || action_changed) h->drag_accepted=None;
    if (!same || action_changed || xr!=h->drag_position.x || yr!=h->drag_position.y)
        h->drag_copy_fallback=FALSE;
    h->drag_copy_requested=copy;
    h->drag_position=(DragPosition){xr,yr,h->a[copy||h->drag_copy_fallback?COPY_ACTION:MOVE_ACTION]};
    preview_action(h);
    if (target==h->window) {
        int x,y;
        Window child;
        if (XTranslateCoordinates(h->dpy,h->root,h->window,xr,yr,&x,&y,&child))
            ui_drop_motion(h->app->ui,logical(h,x),logical(h,y),h->drag_paths);
    } else drag_position(h,FALSE);
}

static XRectangle preview_rect(Host *h, int x, int y, int w, int height)
{
    int left=physical(h,x), top=physical(h,y);
    return (XRectangle){left,top,physical(h,x+w)-left,physical(h,y+height)-top};
}

static void preview_create(Host *h, const Entry *entry, guint count, int x, int y, gboolean copy)
{
    int layers=MIN(DRAG_STACK_DEPTH,count-1);
    int w=physical(h,DRAG_CARD_WIDTH+layers*DRAG_STACK_OFFSET);
    int hgt=physical(h,DRAG_CARD_HEIGHT+layers*DRAG_STACK_OFFSET);
    h->preview_width=w;
    h->preview_height=hgt;
    Visual *visual=DefaultVisual(h->dpy,h->screen);
    int depth=DefaultDepth(h->dpy,h->screen);
    for (int i=0;i<2;++i) {
        h->drag_cards[i]=XCreatePixmap(h->dpy,h->root,w,hgt,depth);
        cairo_surface_t *surface=cairo_xlib_surface_create(h->dpy,h->drag_cards[i],visual,w,hgt);
        ui_drag_preview(h->app->ui,surface,entry,count,i==1);
        cairo_surface_destroy(surface);
    }
    h->drag_preview_copy=copy;
    XSetWindowAttributes attrs={.override_redirect=True,.background_pixmap=h->drag_cards[copy],.save_under=True};
    int px,py;
    preview_position(h,x,y,&px,&py);
    h->drag_preview=XCreateWindow(h->dpy,h->root,px,py,w,hgt,0,depth,InputOutput,
                                  visual,CWOverrideRedirect|CWBackPixmap|CWSaveUnder,&attrs);
    XStoreName(h->dpy,h->drag_preview,"Dirlane drag preview");
    int major,minor;
    if (XShapeQueryVersion(h->dpy,&major,&minor)) {
        XRectangle cards[(DRAG_STACK_DEPTH+1)*3];
        int n=0;
        for (int i=0;i<=layers;++i) {
            int pos=i*DRAG_STACK_OFFSET;
            cards[n++]=preview_rect(h,pos+5,pos,DRAG_CARD_WIDTH-10,DRAG_CARD_HEIGHT);
            cards[n++]=preview_rect(h,pos+2,pos+2,DRAG_CARD_WIDTH-4,DRAG_CARD_HEIGHT-4);
            cards[n++]=preview_rect(h,pos,pos+5,DRAG_CARD_WIDTH,DRAG_CARD_HEIGHT-10);
        }
        XShapeCombineRectangles(h->dpy,h->drag_preview,ShapeBounding,0,0,cards,n,ShapeSet,Unsorted);
        if (major>1 || (major==1 && minor>=1))
            XShapeCombineRectangles(h->dpy,h->drag_preview,ShapeInput,0,0,NULL,0,ShapeSet,Unsorted);
    }
    XMapRaised(h->dpy,h->drag_preview);
}

static void preview_destroy(Host *h)
{
    if (!h->drag_preview) return;
    XDestroyWindow(h->dpy,h->drag_preview);
    h->drag_preview=None;
    for (int i=0;i<2;++i) XFreePixmap(h->dpy,h->drag_cards[i]);
}

void host_drag(Host *h, const GPtrArray *paths, const Entry *entry, int x, int y, unsigned state)
{
    if (!h || !paths->len) return;
    if (h->drag_data) {ui_drag_ended(h->app->ui);return;}
    h->drag_data=uri_data(paths,"","\r\n");
    h->drag_paths=g_ptr_array_ref((GPtrArray *)paths);
    XSetSelectionOwner(h->dpy,h->a[XDND_SELECTION],h->window,h->time);
    if (XGrabPointer(h->dpy,h->window,False,PointerMotionMask|ButtonReleaseMask,GrabModeAsync,
                     GrabModeAsync,None,h->grabbing,h->time)!=GrabSuccess ||
        XGetSelectionOwner(h->dpy,h->a[XDND_SELECTION])!=h->window) {
        host_drag_cancel(h);
        return;
    }
    XGrabKeyboard(h->dpy,h->window,False,GrabModeAsync,GrabModeAsync,h->time);
    int xr,yr;
    Window child;
    XTranslateCoordinates(h->dpy,h->window,h->root,physical(h,x),physical(h,y),&xr,&yr,&child);
    preview_create(h,entry,paths->len,xr,yr,drag_copy_modifier(state));
}

void host_drag_cancel(Host *h)
{
    if (!h || !h->drag_data) return;
    if (!h->drag_dropped) drag_send(h,h->a[LEAVE],0,0,0,0);
    h->drag_peer=h->drag_target=None;
    if (!h->drag_release_time) {
        XUngrabPointer(h->dpy,h->time);
        XUngrabKeyboard(h->dpy,h->time);
    }
    preview_destroy(h);
    if (XGetSelectionOwner(h->dpy,h->a[XDND_SELECTION])==h->window)
        XSetSelectionOwner(h->dpy,h->a[XDND_SELECTION],None,h->time);
    g_clear_pointer(&h->drag_data,g_bytes_unref);
    g_clear_pointer(&h->drag_paths,g_ptr_array_unref);
    h->drag_dropped=h->drag_pending=h->drag_ok=FALSE;
    h->drag_accepted=None;
    h->drag_copy_fallback=FALSE;
    h->drag_retry_at=0;
    h->drag_release_time=CurrentTime;
    ui_drop_leave(h->app->ui);
    ui_drag_ended(h->app->ui);
}

static void drag_finish_release(Host *h)
{
    if (!h->drag_release_time || h->drag_pending || h->drag_dropped || h->drag_retry_at) return;
    if (h->drag_ok && h->drag_target) {
        drag_send(h,h->a[DROP],0,h->drag_release_time,0,0);
        h->drag_dropped=TRUE;
        h->drag_expires=g_get_monotonic_time()+5000000;
    } else host_drag_cancel(h);
}

static void drag_release(Host *h, XButtonEvent *event)
{
    XUngrabPointer(h->dpy,event->time);
    XUngrabKeyboard(h->dpy,event->time);
    preview_destroy(h);
    drag_motion(h,event->x_root,event->y_root,event->state);
    h->drag_release_time=event->time;
    if (h->drag_target==h->window) {
        g_autofree char *dest=ui_drop_target(h->app->ui,logical(h,event->x),logical(h,event->y));
        GPtrArray *paths=g_ptr_array_new_with_free_func(g_free);
        for (guint i=0;i<h->drag_paths->len;++i)
            g_ptr_array_add(paths,g_strdup(h->drag_paths->pdata[i]));
        ui_drop(h->app->ui,paths,dest,h->drag_position.action==h->a[MOVE_ACTION]);
        host_drag_cancel(h);
    } else {
        ui_drag_ended(h->app->ui);
        h->drag_expires=g_get_monotonic_time()+1000000;
        drag_finish_release(h);
    }
}

static gboolean offers_uri(Host *h, XClientMessageEvent *e)
{
    if (!(e->data.l[1]&1))
        return (Atom)e->data.l[2]==h->a[URI]||(Atom)e->data.l[3]==h->a[URI]||(Atom)e->data.l[4]==h->a[URI];
    Atom type;
    int format;
    unsigned long size,tail;
    unsigned char *bytes=NULL;
    gboolean ok=FALSE;
    if (XGetWindowProperty(h->dpy,(Window)e->data.l[0],h->a[XDND_TYPE_LIST],0,1024,False,XA_ATOM,
                           &type,&format,&size,&tail,&bytes)==Success&&format==32&&bytes)
        for (unsigned long i=0;i<size;++i) if (((Atom *)bytes)[i]==h->a[URI]) {ok=TRUE;break;}
    if (bytes) XFree(bytes);
    return ok;
}

static void client_event(Host *h, XClientMessageEvent *e)
{
    Atom type=e->message_type;
    if (type==h->a[WM_PROTOCOLS]&&(Atom)e->data.l[0]==h->a[WM_DELETE]) {
        app_action(h->app,ACT_CLOSE_WINDOW);
    } else if (type==h->a[ENTER] && !h->drop_to) {
        ui_drop_leave(h->app->ui);
        h->drop_source=e->data.l[0];
        h->drop_ok=offers_uri(h,e);
        h->drop_x=h->drop_y=-1;
    } else if (type==h->a[STATUS] && h->drag_pending &&
               ((Window)e->data.l[0]==h->drag_target || (Window)e->data.l[0]==h->drag_peer)) {
        Atom action=e->data.l[4];
        h->drag_pending=FALSE;
        h->drag_ok=(e->data.l[1]&1) && !(h->drag_sent.action==h->a[COPY_ACTION] && action==h->a[MOVE_ACTION]);
        drag_position(h,FALSE);
        if (!h->drag_pending) {
            if (h->drag_ok) {
                h->drag_accepted=action;
                preview_action(h);
            } else if (!h->drag_retried) {
                /* Chromium can decline the first position while its page handles the drag. */
                h->drag_retry_at=g_get_monotonic_time()+120000;
            } else if (h->drag_sent.action==h->a[MOVE_ACTION]) {
                /* Some copy-only targets refuse Move instead of replying with Copy. */
                h->drag_copy_fallback=TRUE;
                h->drag_position.action=h->a[COPY_ACTION];
                drag_position(h,FALSE);
            }
        }
        drag_finish_release(h);
    } else if (type==h->a[FINISHED] && h->drag_dropped &&
               ((Window)e->data.l[0]==h->drag_target || (Window)e->data.l[0]==h->drag_peer)) {
        host_drag_cancel(h);
    } else if (h->drop_source&&(Window)e->data.l[0]==h->drop_source) {
        if (type==h->a[POSITION] && !h->drop_to) {
            int x=(int16_t)((e->data.l[2]>>16)&65535), y=(int16_t)(e->data.l[2]&65535);
            Window child;
            XTranslateCoordinates(h->dpy,h->root,h->window,x,y,&h->drop_x,&h->drop_y,&child);
            if (h->app->dirty) redraw(h);
            int lx=logical(h,h->drop_x), ly=logical(h,h->drop_y);
            if (h->drop_ok) ui_drop_motion(h->app->ui,lx,ly,NULL);
            g_autofree char *dest=h->drop_ok?ui_drop_target(h->app->ui,lx,ly):NULL;
            gboolean ok=dest!=NULL;
            h->drop_move=(Atom)e->data.l[4]==h->a[MOVE_ACTION] && g_strcmp0(dest,UI_DROP_FAVORITES);
            send_client(h,h->drop_source,h->a[STATUS],ok?3:2,0,0,
                        ok?h->a[h->drop_move?MOVE_ACTION:COPY_ACTION]:None);
        } else if (type==h->a[DROP] && !h->drop_to) {
            if (h->app->dirty) redraw(h);
            h->drop_to=h->drop_ok?ui_drop_target(h->app->ui,logical(h,h->drop_x),logical(h,h->drop_y)):NULL;
            ui_drop_leave(h->app->ui);
            if (h->drop_to) {
                h->drop_expires=g_get_monotonic_time()+5000000;
                h->time=e->data.l[2];
                convert(h,h->a[XDND_SELECTION],h->a[URI],h->a[XDND_DATA]);
            } else complete_drop(h,FALSE);
        } else if (type==h->a[LEAVE] && !h->drop_to) {
            h->drop_source=None;
            ui_drop_leave(h->app->ui);
        }
    }
}

static gboolean match_binding(Host *h, KeySym key, KeySym key_without_shift, unsigned mods)
{
    App *app=h->app;
    gboolean menu=ui_menu_active(app->ui);
    gboolean editing=!menu&&app->field!=NORMAL;
    gboolean dragging=h->drag_data&&!h->drag_release_time;
    gboolean normal=!dragging&&!menu&&!editing&&!app->bulk&&!app->deferred&&!app->confirm_path&&!app->purge;
    for (guint i=0;i<h->bindings->len;++i) {
        Binding *b=&g_array_index(h->bindings,Binding,i);
        gboolean edit_binding=!dragging&&editing&&(b->action==ACT_LOCATION||(b->action==ACT_SEARCH&&mods!=0));
        if (!normal&&!edit_binding&&b->action!=ACT_CLOSE_WINDOW) continue;
        if ((key==b->key&&((mods==b->modifiers)||
            (key!=key_without_shift&&(mods&~ShiftMask)==b->modifiers))) ||
            (key_without_shift==b->key&&mods==b->modifiers)) {
            app_action(app,b->action);
            return TRUE;
        }
    }
    return FALSE;
}

static void keypress(Host *h, XKeyEvent *e)
{
    KeySym key=NoSymbol;
    char input[128];
    int n=0;
    if (h->ic) {
        Status status;
        n=Xutf8LookupString(h->ic,e,input,sizeof input,&key,&status);
        if (status==XBufferOverflow) n=0;
    } else n=XLookupString(e,input,sizeof input,&key,NULL);
    KeySym plain=XkbKeycodeToKeysym(h->dpy,e->keycode,0,0);
    if (key==NoSymbol) key=plain;
    unsigned mods=e->state&(ControlMask|ShiftMask|Mod1Mask|Mod4Mask);
    h->time=e->time;
    if (!match_binding(h,key,plain,mods) &&
        ((!h->drag_data||h->drag_release_time)||key==XK_Escape))
        ui_key(h->app->ui,key,mods,input,n);
}

static void resize(Host *h, int width, int height)
{
    h->width=width; h->height=height;
    if (h->back) cairo_surface_destroy(h->back);
    h->back=cairo_image_surface_create(CAIRO_FORMAT_RGB24,MAX(1,width),MAX(1,height));
    cairo_xlib_surface_set_size(h->window_surface,width,height);
    h->app->dirty=TRUE;
}

static void redraw(Host *h)
{
    if (!h->mapped||h->app->quitting) return;
    h->app->dirty=FALSE;
    ui_draw(h->app->ui,h->back,ceil(h->width/h->scale),ceil(h->height/h->scale));
    cairo_t *cr=cairo_create(h->window_surface);
    cairo_set_source_surface(cr,h->back,0,0);
    cairo_set_operator(cr,CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(h->window_surface);
    XFlush(h->dpy);
    int cursor=ui_cursor(h->app->ui);
    if (cursor!=h->cursor) {
        h->cursor=cursor;
        XDefineCursor(h->dpy,h->window,h->cursors[cursor]);
    }
}

static XSizeHints window_size_hints(Host *h)
{
    return (XSizeHints){.flags=PMinSize,
        .min_width=MIN(physical(h,460),DisplayWidth(h->dpy,h->screen)),
        .min_height=MIN(physical(h,325),DisplayHeight(h->dpy,h->screen))};
}

static void refresh_scale(Host *h)
{
    XrmDatabase db=resources(h);
    double scale=display_scale(h,db);
    if (db) XrmDestroyDatabase(db);
    if (scale==h->scale) return;
    h->scale=scale;
    ui_set_scale(h->app->ui,scale);
    ui_drop_leave(h->app->ui);
    XSizeHints size=window_size_hints(h);
    XSetWMNormalHints(h->dpy,h->window,&size);
    if (h->width<size.min_width || h->height<size.min_height)
        XResizeWindow(h->dpy,h->window,MAX(h->width,size.min_width),MAX(h->height,size.min_height));
}

static void event(Host *h, XEvent *e)
{
    switch (e->type) {
    case Expose: if (!e->xexpose.count) h->app->dirty=TRUE; break;
    case MapNotify:
        if (e->xmap.window==h->window) {h->mapped=TRUE; h->app->dirty=TRUE;}
        break;
    case ConfigureNotify:
        if (e->xconfigure.window==h->window &&
            (e->xconfigure.width!=h->width||e->xconfigure.height!=h->height))
            resize(h,e->xconfigure.width,e->xconfigure.height);
        break;
    case DestroyNotify:
        if (e->xdestroywindow.window==h->settings_window) {watch_settings(h);refresh_scale(h);}
        break;
    case FocusIn: if (h->ic) XSetICFocus(h->ic); break;
    case FocusOut: if (h->ic) XUnsetICFocus(h->ic); break;
    case KeyPress: case KeyRelease:
        if (e->type==KeyPress) keypress(h,&e->xkey);
        if (h->drag_data && !h->drag_release_time) {
            h->time=e->xkey.time;
            Window root,child;
            int x,y,wx,wy;
            unsigned state;
            if (XQueryPointer(h->dpy,h->root,&root,&child,&x,&y,&wx,&wy,&state))
                drag_motion(h,x,y,state);
        }
        break;
    case ButtonPress: case ButtonRelease: {
        XButtonEvent *b=&e->xbutton;
        h->time=b->time;
        /* Selection and navigation can change the layout between X events. */
        if (h->app->dirty) redraw(h);
        if (e->type==ButtonRelease&&b->button==Button1&&h->drag_data&&!h->drag_release_time)
            drag_release(h,b);
        else ui_pointer(h->app->ui,logical(h,b->x),logical(h,b->y),b->button,e->type==ButtonPress,b->state,b->time);
        break;
    }
    case MotionNotify:
        h->time=e->xmotion.time;
        ui_motion(h->app->ui,logical(h,e->xmotion.x),logical(h,e->xmotion.y),e->xmotion.state);
        if (h->drag_data&&!h->drag_release_time) drag_motion(h,e->xmotion.x_root,e->xmotion.y_root,e->xmotion.state);
        break;
    case EnterNotify: h->inside=TRUE; break;
    case LeaveNotify: h->inside=FALSE; ui_leave(h->app->ui); break;
    case SelectionRequest: selection_request(h,&e->xselectionrequest); break;
    case SelectionClear:
        if (e->xselectionclear.selection==h->a[XDND_SELECTION]) host_drag_cancel(h);
        break;
    case SelectionNotify: selection_received(h,&e->xselection); break;
    case PropertyNotify:
        if ((e->xproperty.window==h->root && e->xproperty.atom==XA_RESOURCE_MANAGER) ||
            (e->xproperty.window==h->settings_window && e->xproperty.atom==h->a[XSETTINGS_SETTINGS]))
            refresh_scale(h);
        else property_event(h,&e->xproperty);
        break;
    case ClientMessage:
        if (e->xclient.window==h->root && e->xclient.message_type==h->a[MANAGER] &&
            e->xclient.format==32 && (Atom)e->xclient.data.l[1]==h->settings_selection) {
            watch_settings(h);
            refresh_scale(h);
        } else if (e->xclient.window==h->window) client_event(h,&e->xclient);
        break;
    }
}

void host_raise(Host *h)
{
    if (!h) return;
    XMapRaised(h->dpy,h->window);
    XEvent event={.xclient={.type=ClientMessage,.window=h->window,.message_type=h->a[NET_ACTIVE],
                             .format=32,.data.l={2,h->time,None,0,0}}};
    XSendEvent(h->dpy,h->root,False,SubstructureNotifyMask|SubstructureRedirectMask,&event);
    XFlush(h->dpy);
}

char *host_parent_id(Host *h)
{
    return h?g_strdup_printf("x11:%lx",h->window):g_strdup("");
}

static gboolean drain(Host *h)
{
    while (!h->app->quitting && XPending(h->dpy)) {
        XEvent e;
        XNextEvent(h->dpy,&e);
        if (!XFilterEvent(&e,None)) event(h,&e);
        if (h->app->dirty&&XPending(h->dpy)&&
            (e.type==ButtonPress||e.type==ButtonRelease||e.type==KeyPress)) redraw(h);
    }
    return !h->app->quitting;
}

static gboolean ready(int fd, GIOCondition flags, gpointer data)
{
    (void)fd;
    Host *h=data;
    if (flags&(G_IO_HUP|G_IO_ERR|G_IO_NVAL)) app_quit(h->app,1);
    drain(h);
    if (h->app->dirty) redraw(h);
    return G_SOURCE_CONTINUE;
}

static gboolean message(int, GIOCondition, gpointer);

static void register_ipc(Host *h, gint64 now)
{
    h->next_ipc_attempt=now+1000000;
    if (ipc_init(&h->ipc)&&ipc_listen(&h->ipc))
        h->ipc_source=g_unix_fd_add(h->ipc.server,G_IO_IN,message,h);
}

static gboolean tick(gpointer data)
{
    Host *h=data;
    drain(h);
    gint64 now=g_get_monotonic_time();
    if (h->ipc_enabled&&!h->ipc_source&&now>=h->next_ipc_attempt) register_ipc(h,now);
    if (h->app->notice_until&&now>=h->app->notice_until) {
        h->app->notice_until=0;
        h->app->dirty=TRUE;
    }
    if (h->drag_release_time&&now>=h->drag_expires) host_drag_cancel(h);
    if (h->drag_retry_at&&now>=h->drag_retry_at) drag_position(h,TRUE);
    if (h->drop_expires&&now>=h->drop_expires&&!(h->receive.bytes&&h->receive.drop)) complete_drop(h,FALSE);
    if (h->receive.bytes&&now>=h->receive.expires) {
        if (h->receive.drop) complete_drop(h,FALSE);
        g_clear_pointer(&h->receive.bytes,g_byte_array_unref);
    }
    for (guint i=h->outgoing->len;i;--i) {
        Outgoing *send=h->outgoing->pdata[i-1];
        if (send->expires<=now) g_ptr_array_remove_index_fast(h->outgoing,i-1);
    }
    if (h->app->dirty && ((h->drop_source && !h->drop_to) || h->drag_target==h->window))
        redraw(h);
    ui_drop_tick(h->app->ui,now);
    if (h->app->dirty || (h->app->job&&now-h->frame_at>100000) ||
        (h->inside&&now-h->frame_at>600000)) {
        redraw(h);
        h->frame_at=now;
    }
    return G_SOURCE_CONTINUE;
}

static gboolean stopped(gpointer data)
{
    Host *h=data;
    app_action(h->app,ACT_CLOSE_WINDOW);
    return G_SOURCE_CONTINUE;
}

static gboolean message(int fd, GIOCondition flags, gpointer data)
{
    (void)fd; (void)flags;
    Host *h=data;
    char bytes[IPC_MAX];
    size_t size;
    int conn=ipc_accept(&h->ipc,bytes,&size);
    if (conn>=0) {
        const char *argv[256];
        int n=0;
        for (size_t at=0;at<size&&n<(int)ARRAY_SIZE(argv);at+=strlen(bytes+at)+1) argv[n++]=bytes+at;
        gboolean success;
        char *answer=command(h->app,n,argv,&success);
        ipc_reply(conn,success,answer);
        g_free(answer);
    }
    return G_SOURCE_CONTINUE;
}

static void setup_properties(Host *h)
{
    App *a=h->app;
    const char *title=a->pick.title?a->pick.title:"Dirlane";
    unsigned long protocol=5;
    XChangeProperty(h->dpy,h->window,h->a[AWARE],XA_ATOM,32,PropModeReplace,(unsigned char *)&protocol,1);
    XChangeProperty(h->dpy,h->window,h->a[DIRLANE_WINDOW],XA_CARDINAL,32,PropModeReplace,(unsigned char *)&protocol,1);
    XStoreName(h->dpy,h->window,title);
    XChangeProperty(h->dpy,h->window,h->a[NET_NAME],h->a[UTF8],8,PropModeReplace,(const unsigned char *)title,strlen(title));
    XClassHint hint={"dirlane",a->pick.mode==BROWSE?"Dirlane":"DirlanePicker"};
    XSetClassHint(h->dpy,h->window,&hint);
    XSetWMProtocols(h->dpy,h->window,&h->a[WM_DELETE],1);
    XSizeHints size=window_size_hints(h);
    XSetWMNormalHints(h->dpy,h->window,&size);
    if (a->pick.mode!=BROWSE) {
        XChangeProperty(h->dpy,h->window,h->a[NET_TYPE],XA_ATOM,32,PropModeReplace,(unsigned char *)&h->a[NET_DIALOG],1);
        if (a->pick.modal) XChangeProperty(h->dpy,h->window,h->a[NET_STATE],XA_ATOM,32,PropModeReplace,(unsigned char *)&h->a[NET_MODAL],1);
        if (a->pick.parent&&g_str_has_prefix(a->pick.parent,"x11:")) {
            char *end;
            unsigned long id=strtoul(a->pick.parent+4,&end,16);
            XWindowAttributes parent;
            if (id&&!*end&&XGetWindowAttributes(h->dpy,id,&parent)) {
                XSetTransientForHint(h->dpy,h->window,id);
                int x,y;
                Window child;
                if (XTranslateCoordinates(h->dpy,id,h->root,0,0,&x,&y,&child))
                    XMoveWindow(h->dpy,h->window,MAX(0,x+(parent.width-h->width)/2),MAX(0,y+(parent.height-h->height)/2));
                h->parent=id;
            }
        }
    }
}

static Cursor grabbing_cursor(Host *h)
{
    static const char *const hand[] = {
        "       ##",
        "    ###+###",
        "   #++#++#+##",
        "   #++#++#++##",
        " ###+#++#++#++#",
        "#++#++++++++++#",
        "#++#++++++++++#",
        " #+++##+++++++#",
        " #++#+++++++++#",
        "  #+++++++++++#",
        "   #+++++++++#",
        "    #++++++++#",
        "     #++++++#",
        "     #++++++#",
        "     ########",
    };
    enum { WIDTH = 16, HEIGHT = ARRAY_SIZE(hand), STRIDE = WIDTH / 8 };
    char source[HEIGHT * STRIDE]={0}, mask[HEIGHT * STRIDE]={0};
    for (unsigned y=0;y<HEIGHT;++y)
        for (unsigned x=0;hand[y][x];++x) {
            unsigned byte=y*STRIDE+x/8, bit=1u<<(x%8);
            if (hand[y][x]!=' ') mask[byte]|=bit;
            if (hand[y][x]=='#') source[byte]|=bit;
        }
    Pixmap src=XCreateBitmapFromData(h->dpy,h->root,source,WIDTH,HEIGHT);
    Pixmap alpha=XCreateBitmapFromData(h->dpy,h->root,mask,WIDTH,HEIGHT);
    XColor black={0},white={.red=65535,.green=65535,.blue=65535};
    Cursor cursor=XCreatePixmapCursor(h->dpy,src,alpha,&black,&white,8,7);
    XFreePixmap(h->dpy,src);
    XFreePixmap(h->dpy,alpha);
    return cursor;
}

int host_run(App *a, gboolean primary)
{
    Host h={.app=a,.ipc={.server=-1,.lock=-1},.ipc_enabled=primary};
    h.dpy=XOpenDisplay(NULL);
    if (!h.dpy) {
        g_printerr("dirlane: cannot open the X11 display\n");
        return 2;
    }
    a->host=&h;
    XSetErrorHandler(tolerate_window_errors);
    h.screen=DefaultScreen(h.dpy);
    h.root=RootWindow(h.dpy,h.screen);
    XInternAtoms(h.dpy,(char **)atom_names,ATOM_COUNT,False,h.a);
    XSelectInput(h.dpy,h.root,StructureNotifyMask|PropertyChangeMask);
    char selection[32];
    g_snprintf(selection,sizeof selection,"_XSETTINGS_S%d",h.screen);
    h.settings_selection=XInternAtom(h.dpy,selection,False);
    watch_settings(&h);
    XrmInitialize();
    XrmDatabase db=resources(&h);
    host_theme(db,&a->config);
    h.scale=display_scale(&h,db);
    if (db) XrmDestroyDatabase(db);
    add_font("Geist-Regular.ttf");add_font("GeistMono-Regular.ttf");
    cui_color colors[COLOR_COUNT];
    for (int i=0;i<COLOR_COUNT;++i) colors[i]=parse_color(&h,a->config.colors[i],i);
    for (int i=SIDEBAR;i<=SURFACE;++i) {
        const char *def=color_defaults[i];
        if (strcmp(a->config.colors[i],def) || !strcmp(a->config.colors[BG],color_defaults[BG])) continue;
        float p=i==SIDEBAR?.038f:.084f;
        cui_color bg=colors[BG], fg=colors[TEXT];
        colors[i]=(cui_color){bg.r+(fg.r-bg.r)*p,bg.g+(fg.g-bg.g)*p,bg.b+(fg.b-bg.b)*p,255};
    }
    a->ui=ui_new(a,colors);
    if (!a->ui) {XCloseDisplay(h.dpy);a->host=NULL;return 2;}
    ui_set_scale(a->ui,h.scale);
    h.outgoing=g_ptr_array_new_with_free_func(outgoing_free);
    bindings(&h);
    h.width=MIN(physical(&h,a->config.width),DisplayWidth(h.dpy,h.screen));
    h.height=MIN(physical(&h,a->config.height),DisplayHeight(h.dpy,h.screen));
    int x=MAX(0,(DisplayWidth(h.dpy,h.screen)-h.width)/2),y=MAX(0,(DisplayHeight(h.dpy,h.screen)-h.height)/2);
    h.window=XCreateSimpleWindow(h.dpy,h.root,x,y,h.width,h.height,0,0,BlackPixel(h.dpy,h.screen));
    long mask=ExposureMask|StructureNotifyMask|KeyPressMask|KeyReleaseMask|ButtonPressMask|ButtonReleaseMask|PointerMotionMask|
              EnterWindowMask|LeaveWindowMask|FocusChangeMask|PropertyChangeMask;
    XSetLocaleModifiers("");
    h.im=XOpenIM(h.dpy,NULL,NULL,NULL);
    if (h.im) {
        h.ic=XCreateIC(h.im,XNInputStyle,XIMPreeditNothing|XIMStatusNothing,
                       XNClientWindow,h.window,XNFocusWindow,h.window,NULL);
        if (h.ic) {
            long more=0;
            XGetICValues(h.ic,XNFilterEvents,&more,NULL);
            mask|=more;
        }
    }
    XSelectInput(h.dpy,h.window,mask);
    setup_properties(&h);
    h.cursors[0]=XCreateFontCursor(h.dpy,XC_left_ptr);
    h.cursors[1]=XCreateFontCursor(h.dpy,XC_sb_h_double_arrow);
    h.cursors[2]=XCreateFontCursor(h.dpy,XC_xterm);
    h.grabbing=grabbing_cursor(&h);
    h.window_surface=cairo_xlib_surface_create(h.dpy,h.window,DefaultVisual(h.dpy,h.screen),h.width,h.height);
    resize(&h,h.width,h.height);
    if (primary) register_ipc(&h,g_get_monotonic_time());
    h.events=g_unix_fd_add(ConnectionNumber(h.dpy),G_IO_IN|G_IO_HUP|G_IO_ERR,ready,&h);
    h.ticker=g_timeout_add(28,tick,&h);
    h.sigterm=g_unix_signal_add(SIGTERM,stopped,&h);
    h.sigint=g_unix_signal_add(SIGINT,stopped,&h);
    a->loop=g_main_loop_new(NULL,FALSE);
    XMapRaised(h.dpy,h.window);
    XFlush(h.dpy);
    if (a->pick.mode==SAVE_FILE) app_field(a,SAVE_NAME,a->pick.name,NULL);
    g_main_loop_run(a->loop);
    g_main_loop_unref(a->loop); a->loop=NULL;
    if (h.ipc_source) g_source_remove(h.ipc_source);
    g_source_remove(h.events);g_source_remove(h.ticker);g_source_remove(h.sigterm);g_source_remove(h.sigint);
    ipc_close(&h.ipc);
    if (h.drag_data) host_drag_cancel(&h);
    ui_free(a->ui);a->ui=NULL;
    cairo_surface_destroy(h.back);
    cairo_surface_destroy(h.window_surface);
    if (h.ic) XDestroyIC(h.ic);
    if (h.im) XCloseIM(h.im);
    XDestroyWindow(h.dpy,h.window);
    XCloseDisplay(h.dpy);
    g_clear_pointer(&h.clipboard_text,g_bytes_unref);
    g_clear_pointer(&h.clipboard_uri,g_bytes_unref);
    g_clear_pointer(&h.clipboard_gnome,g_bytes_unref);
    g_clear_pointer(&h.receive.bytes,g_byte_array_unref);
    g_free(h.drop_to);
    g_ptr_array_unref(h.outgoing);
    g_array_unref(h.bindings);
    a->host=NULL;
    return a->result;
}
