#include "dirlane.h"

#include <errno.h>
#include <fnmatch.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PORTAL_NAME "org.freedesktop.impl.portal.desktop.dirlane"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define PORTAL_IFACE "org.freedesktop.impl.portal.FileChooser"
#define REQUEST_IFACE "org.freedesktop.impl.portal.Request"
#define FILE_MANAGER "org.freedesktop.FileManager1"
#define FILE_PATH "/org/freedesktop/FileManager1"
#define PICK_TYPE "(ssa{sv})"

static char *bytestring(GVariant *value)
{
    gsize len;
    const char *bytes = g_variant_get_fixed_array(value, &len, 1);
    if (!len || bytes[len - 1] || memchr(bytes, 0, len - 1)) return NULL;
    return g_strndup(bytes, len - 1);
}

static char *option_path(GVariant *options, const char *key)
{
    GVariant *value = g_variant_lookup_value(options, key, G_VARIANT_TYPE_BYTESTRING);
    char *path = value ? bytestring(value) : NULL;
    g_clear_pointer(&value, g_variant_unref);
    if (path && !g_path_is_absolute(path)) g_clear_pointer(&path, g_free);
    return path;
}

static char *strip_mnemonic(const char *text)
{
    GString *str = g_string_new(NULL);
    for (; *text; ++text) {
        if (*text == '_' && text[1]) ++text;
        g_string_append_c(str, *text);
    }
    return g_string_free(str, FALSE);
}

static void pick_choices(Pick *pick)
{
    pick->choice_values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (!pick->choices) return;
    GVariantIter iter;
    g_variant_iter_init(&iter, pick->choices);
    GVariant *row;
    while ((row = g_variant_iter_next_value(&iter))) {
        const char *id, *label, *selected;
        GVariant *options;
        g_variant_get(row, "(&s&s@a(ss)&s)", &id, &label, &options, &selected);
        if (!g_variant_n_children(options)) {
            g_hash_table_insert(pick->choice_values, g_strdup(id), g_strdup(!strcmp(selected, "true") ? "true" : "false"));
        } else {
            GVariantIter entries;
            const char *key, *name, *choice = NULL;
            g_variant_iter_init(&entries, options);
            while (g_variant_iter_loop(&entries, "(&s&s)", &key, &name)) {
                if (!choice) {
                    GVariant *first = g_variant_get_child_value(options, 0);
                    g_variant_get_child(first, 0, "&s", &choice);
                    g_hash_table_replace(pick->choice_values, g_strdup(id), g_strdup(choice));
                    g_variant_unref(first);
                }
                if (!strcmp(key, selected)) {
                    g_hash_table_replace(pick->choice_values, g_strdup(id), g_strdup(selected));
                    break;
                }
            }
        }
        g_variant_unref(options);
        g_variant_unref(row);
    }
}

gboolean pick_from_variant(Pick *pick, const char *serialized, char **error_text)
{
    GError *error = NULL;
    GVariant *value = g_variant_parse(G_VARIANT_TYPE(PICK_TYPE), serialized, NULL, NULL, &error);
    if (!value) {
        *error_text = g_strdup(error->message);
        g_error_free(error);
        return FALSE;
    }
    const char *method = NULL, *parent = NULL;
    GVariant *options;
    g_variant_get(value, "(&s&s@a{sv})", &method, &parent, &options);
    pick->parent = g_strdup(parent);
    gboolean directory = FALSE;
    g_variant_lookup(options, "directory", "b", &directory);
    pick->mode = !strcmp(method, "SaveFile") ? SAVE_FILE :
                 (!strcmp(method, "SaveFiles") || directory) ? OPEN_FOLDER : OPEN_FILE;
    if (!strcmp(method, "SaveFiles"))
        pick->files = g_variant_lookup_value(options, "files", G_VARIANT_TYPE("aay"));
    pick->modal = TRUE;
    g_variant_lookup(options, "modal", "b", &pick->modal);
    g_variant_lookup(options, "multiple", "b", &pick->multiple);
    const char *accept = NULL, *title = NULL;
    if (g_variant_lookup(options, "accept_label", "&s", &accept)) pick->accept = strip_mnemonic(accept);
    if (g_variant_lookup(options, "dirlane-title", "&s", &title)) pick->title = g_strdup(title);
    if (!pick->title || !*pick->title) {
        g_free(pick->title);
        pick->title = g_strdup(pick->mode == SAVE_FILE ? "Save File" :
                               pick->mode == OPEN_FOLDER ? "Select Folder" : "Open File");
    }
    if (!pick->accept || !*pick->accept) {
        g_free(pick->accept);
        pick->accept = g_strdup(pick->mode == SAVE_FILE || pick->files ? "Save" :
                                pick->mode == OPEN_FOLDER ? "Select" : "Open");
    }
    pick->location = option_path(options, "current_folder");
    g_variant_lookup(options, "current_name", "s", &pick->name);
    char *file = option_path(options, "current_file");
    if (file) {
        if (!pick->location) pick->location = g_path_get_dirname(file);
        if (!pick->name) pick->name = g_filename_display_basename(file);
        pick->existing_save = TRUE;
        g_free(file);
    }
    pick->filters = g_variant_lookup_value(options, "filters", G_VARIANT_TYPE("a(sa(us))"));
    pick->current_filter = g_variant_lookup_value(options, "current_filter", G_VARIANT_TYPE("(sa(us))"));
    if (pick->current_filter) {
        gboolean found = FALSE;
        if (pick->filters) {
            for (gsize i = 0; i < g_variant_n_children(pick->filters); ++i) {
                GVariant *row = g_variant_get_child_value(pick->filters, i);
                found = g_variant_equal(row, pick->current_filter);
                g_variant_unref(row);
                if (found) {pick->filter=i;break;}
            }
        }
        if (!found) {
            GVariantBuilder filters;
            g_variant_builder_init(&filters,G_VARIANT_TYPE("a(sa(us))"));
            g_variant_builder_add_value(&filters,pick->current_filter);
            if (pick->filters) {
                for (gsize i=0;i<g_variant_n_children(pick->filters);++i) {
                    GVariant *row=g_variant_get_child_value(pick->filters,i);
                    g_variant_builder_add_value(&filters,row);
                    g_variant_unref(row);
                }
            }
            g_clear_pointer(&pick->filters,g_variant_unref);
            pick->filters=g_variant_ref_sink(g_variant_builder_end(&filters));
        }
    }
    pick->choices = g_variant_lookup_value(options, "choices", G_VARIANT_TYPE("a(ssa(ss)s)"));
    pick_choices(pick);
    g_variant_unref(options);
    g_variant_unref(value);
    return TRUE;
}

void pick_clear(Pick *pick)
{
    g_free(pick->title); g_free(pick->accept); g_free(pick->name); g_free(pick->parent); g_free(pick->location);
    g_clear_pointer(&pick->filters,g_variant_unref);
    g_clear_pointer(&pick->current_filter,g_variant_unref);
    g_clear_pointer(&pick->choices,g_variant_unref);
    g_clear_pointer(&pick->files,g_variant_unref);
    g_clear_pointer(&pick->choice_values,g_hash_table_unref);
}

gboolean pick_match(const Pick *pick, const Entry *e)
{
    if (e->directory) return TRUE;
    if (pick->mode==OPEN_FOLDER||pick->mode==EXTRACT_FOLDER) return FALSE;
    if (!pick->filters||!g_variant_n_children(pick->filters)) return TRUE;
    GVariant *current = g_variant_get_child_value(pick->filters,pick->filter);
    GVariant *rules = g_variant_get_child_value(current,1);
    gboolean match = !g_variant_n_children(rules);
    GVariantIter it;
    g_variant_iter_init(&it,rules);
    guint kind;
    const char *pattern;
    while (!match&&g_variant_iter_loop(&it,"(u&s)",&kind,&pattern)) {
        if (!kind) match = fnmatch(pattern,e->name,0) == 0;
        else if (kind==1) {
            size_t len = strlen(pattern);
            match = (len >= 2 && !strcmp(pattern+len-2,"/*") && !strncmp(pattern,e->content_type,len-1)) ||
                    g_content_type_is_a(e->content_type,pattern) || g_content_type_is_mime_type(e->content_type,pattern);
        }
    }
    g_variant_unref(rules);
    g_variant_unref(current);
    return match;
}

static void add_uri(GVariantBuilder *uris, const char *path)
{
    char *uri = g_filename_to_uri(path,NULL,NULL);
    if (uri) {
        g_variant_builder_add(uris,"s",uri);
        g_free(uri);
    }
}

static gboolean add_save_files(const Pick *pick, const char *directory, GVariantBuilder *uris)
{
    GHashTable *used=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,NULL);
    GVariantIter it;
    g_variant_iter_init(&it,pick->files);
    GVariant *name;
    gboolean ok=TRUE;
    while ((name=g_variant_iter_next_value(&it))) {
        char *base=bytestring(name);
        g_variant_unref(name);
        if (!valid_name(base)) {g_free(base);ok=FALSE;break;}
        char *path=g_build_filename(directory,base,NULL);
        const char *ext=strrchr(base,'.');
        if (!ext||ext==base) ext=base+strlen(base);
        unsigned n=2;
        struct stat st;
        while ((g_lstat(path,&st)==0||g_hash_table_contains(used,path))&&n<100000) {
            char *new_name=g_strdup_printf("%.*s (%u)%s",(int)MIN(ext-base,228),base,n++,ext);
            g_free(path);
            path=g_build_filename(directory,new_name,NULL);
            g_free(new_name);
        }
        g_free(base);
        if (n==100000) {g_free(path);ok=FALSE;break;}
        add_uri(uris,path);
        g_hash_table_add(used,path);
    }
    g_hash_table_unref(used);
    return ok;
}

void pick_result(App *app)
{
    if (app->result || !app->outputs->len) return;
    if (!app->portal_result) {
        for (guint i=0;i<app->outputs->len;++i) {
            const char *path=app->outputs->pdata[i];
            fwrite(path,1,strlen(path)+1,stdout);
        }
        if (fflush(stdout)==EOF) app->result=2;
        return;
    }
    Pick *pick=&app->pick;
    GVariantBuilder dict,uris;
    g_variant_builder_init(&dict,G_VARIANT_TYPE_VARDICT);
    g_variant_builder_init(&uris,G_VARIANT_TYPE_STRING_ARRAY);
    gboolean ok=TRUE,writable=TRUE;
    if (pick->files) ok=add_save_files(pick,app->outputs->pdata[0],&uris);
    else for (guint i=0;i<app->outputs->len;++i) {
        const char *path=app->outputs->pdata[i];
        add_uri(&uris,path);
        if (access(path,W_OK)) writable=FALSE;
    }
    if (!ok) {
        g_variant_builder_clear(&dict);
        g_variant_builder_clear(&uris);
        app->result=2;
        return;
    }
    g_variant_builder_add(&dict,"{sv}","uris",g_variant_builder_end(&uris));
    if (pick->mode==OPEN_FILE||pick->mode==OPEN_FOLDER)
        g_variant_builder_add(&dict,"{sv}","writable",g_variant_new_boolean(writable));
    if (pick->filters&&g_variant_n_children(pick->filters)) {
        GVariant *filter=g_variant_get_child_value(pick->filters,pick->filter);
        g_variant_builder_add(&dict,"{sv}","current_filter",filter);
        g_variant_unref(filter);
    }
    if (pick->choice_values&&g_hash_table_size(pick->choice_values)) {
        GVariantBuilder choices;
        g_variant_builder_init(&choices,G_VARIANT_TYPE("a(ss)"));
        GHashTableIter it;
        gpointer key,value;
        g_hash_table_iter_init(&it,pick->choice_values);
        while (g_hash_table_iter_next(&it,&key,&value)) g_variant_builder_add(&choices,"(ss)",key,value);
        g_variant_builder_add(&dict,"{sv}","choices",g_variant_builder_end(&choices));
    }
    GVariant *variant=g_variant_ref_sink(g_variant_builder_end(&dict));
    char *serialized=g_variant_print(variant,TRUE);
    g_print("%s\n",serialized);
    g_free(serialized);
    g_variant_unref(variant);
}

static const char chooser_xml[]=
    "<node><interface name='" PORTAL_IFACE "'>"
    "<property name='version' type='u' access='read'/>"
#define PICK_METHOD(method) "<method name='" method "'><arg type='o' direction='in'/>" \
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>" \
    "<arg type='a{sv}' direction='in'/><arg type='u' direction='out'/><arg type='a{sv}' direction='out'/></method>"
    PICK_METHOD("OpenFile") PICK_METHOD("SaveFile") PICK_METHOD("SaveFiles")
#undef PICK_METHOD
    "</interface></node>";

static const char request_xml[]=
    "<node><interface name='" REQUEST_IFACE "'><property name='version' type='u' access='read'/>"
    "<method name='Close'/><signal name='Created'/></interface></node>";

static const char manager_xml[]=
    "<node><interface name='" FILE_MANAGER "'>"
#define FILE_METHOD(method) "<method name='" method "'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    FILE_METHOD("ShowFolders") FILE_METHOD("ShowItems") FILE_METHOD("ShowItemProperties")
#undef FILE_METHOD
    "</interface></node>";

typedef struct {
    GMainLoop *loop;
    GDBusConnection *bus;
    GDBusNodeInfo *request;
    guint registration;
    int code;
} Service;

typedef struct {
    GDBusMethodInvocation *call;
    GDBusConnection *bus;
    GSubprocess *child;
    char *sender;
    guint object, watch;
    gboolean cancelled;
} Request;

static void cancel_request(Request *request)
{
    if (request->cancelled) return;
    request->cancelled=TRUE;
    g_subprocess_send_signal(request->child,SIGTERM);
}

static void vanished(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus; (void)name;
    cancel_request(data);
}

static void request_call(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                         const char *method, GVariant *args, GDBusMethodInvocation *call, gpointer data)
{
    (void)bus; (void)path; (void)interface; (void)method; (void)args;
    Request *request=data;
    if (strcmp(sender,request->sender)) {
        g_dbus_method_invocation_return_error_literal(call,G_DBUS_ERROR,G_DBUS_ERROR_ACCESS_DENIED,"Request belongs to another client");
        return;
    }
    cancel_request(request);
    g_dbus_method_invocation_return_value(call,NULL);
}

static GVariant *property(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                          const char *name, GError **error, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)name; (void)error; (void)data;
    return g_variant_new_uint32(!strcmp(interface,REQUEST_IFACE)?2:4);
}

static const GDBusInterfaceVTable request_vtable={.method_call=request_call,.get_property=property};

static void respond(GDBusMethodInvocation *call, guint32 status, GVariant *dict)
{
    if (!dict) dict=g_variant_new_array(G_VARIANT_TYPE("{sv}"),NULL,0);
    g_dbus_method_invocation_return_value(call,g_variant_new("(u@a{sv})",status,dict));
}

static void picker_done(GObject *source, GAsyncResult *answer, gpointer data)
{
    Request *r=data;
    GError *error=NULL;
    char *output=NULL;
    GSubprocess *child=G_SUBPROCESS(source);
    gboolean read=g_subprocess_communicate_utf8_finish(child,answer,&output,NULL,&error);
    g_clear_error(&error);
    GVariant *dict=NULL;
    guint32 status=2;
    if (r->cancelled||(read&&g_subprocess_get_if_exited(child)&&g_subprocess_get_exit_status(child)==1)) {
        status=1;
    } else if (read&&g_subprocess_get_successful(child)&&output) {
        dict=g_variant_parse(G_VARIANT_TYPE_VARDICT,output,NULL,NULL,&error);
        if (dict) status=0;
        g_clear_error(&error);
    }
    if (r->watch) g_bus_unwatch_name(r->watch);
    if (r->object) g_dbus_connection_unregister_object(r->bus,r->object);
    respond(r->call,status,dict);
    g_clear_object(&r->child);
    g_clear_object(&r->bus);
    g_free(r->sender);
    g_free(output);
    g_free(r);
}

static void choose_call(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                        const char *method, GVariant *args, GDBusMethodInvocation *call, gpointer data)
{
    (void)path; (void)interface;
    Service *service=data;
    const char *handle,*application,*parent,*title;
    GVariant *options;
    g_variant_get(args,"(&o&s&s&s@a{sv})",&handle,&application,&parent,&title,&options);
    (void)application;
    GVariantDict dict;
    g_variant_dict_init(&dict,options);
    g_variant_dict_insert(&dict,"dirlane-title","s",title);
    GVariant *request=g_variant_ref_sink(g_variant_new("(ss@a{sv})",method,parent,g_variant_dict_end(&dict)));
    char *serialized=g_variant_print(request,TRUE);
    g_variant_unref(request);
    g_variant_unref(options);
    const char *argv[]={executable,"--portal-pick",serialized,NULL};
    GError *error=NULL;
    GSubprocess *child=g_subprocess_newv(argv,G_SUBPROCESS_FLAGS_STDOUT_PIPE,&error);
    g_free(serialized);
    if (!child) {
        g_printerr("dirlane: portal: %s\n",error->message);
        g_error_free(error);
        respond(call,2,NULL);
        return;
    }
    Request *r=g_new0(Request,1);
    r->call=call;r->bus=g_object_ref(bus);r->child=child;r->sender=g_strdup(sender);
    r->object=g_dbus_connection_register_object(bus,handle,service->request->interfaces[0],&request_vtable,r,NULL,&error);
    if (!r->object) {
        g_printerr("dirlane: portal: %s\n",error->message);
        g_error_free(error);
        cancel_request(r);
    } else {
        r->watch=g_bus_watch_name_on_connection(bus,sender,G_BUS_NAME_WATCHER_FLAGS_NONE,NULL,vanished,r,NULL);
        g_dbus_connection_emit_signal(bus,sender,handle,REQUEST_IFACE,"Created",NULL,NULL);
    }
    g_subprocess_communicate_utf8_async(child,NULL,NULL,picker_done,r);
}

static void manager_call(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                         const char *method, GVariant *args, GDBusMethodInvocation *call, gpointer data)
{
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    char **uris;
    const char *startup;
    g_variant_get(args,"(^as&s)",&uris,&startup);
    (void)startup;
    gboolean folders=!strcmp("ShowFolders",method);
    gboolean properties=!strcmp("ShowItemProperties",method);
    GHashTable *groups=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,(GDestroyNotify)g_ptr_array_unref);
    for (char **uri=uris;*uri;++uri) {
        char *name=absolute(*uri,NULL);
        if (!g_str_has_prefix(*uri,"file:")&&strcmp(*uri,TRASH)) g_clear_pointer(&name,g_free);
        if (!name) continue;
        char *parent=folders?g_strdup(name):g_path_get_dirname(name);
        GPtrArray *group=g_hash_table_lookup(groups,parent);
        if (!group) {
            group=g_ptr_array_new_with_free_func(g_free);
            g_ptr_array_add(group,g_strdup(executable));
            g_ptr_array_add(group,g_strdup("--new-window"));
            if (!folders) g_ptr_array_add(group,g_strdup(properties?"--properties":"--reveal"));
            g_hash_table_insert(groups,g_strdup(parent),group);
        }
        g_ptr_array_add(group,name);
        g_free(parent);
    }
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it,groups);
    while (g_hash_table_iter_next(&it,NULL,&value)) {
        GPtrArray *group=value;
        g_ptr_array_add(group,NULL);
        app_spawn((const char *const *)group->pdata,NULL,NULL);
    }
    g_hash_table_unref(groups);
    g_strfreev(uris);
    g_dbus_method_invocation_return_value(call,NULL);
}

static const GDBusInterfaceVTable chooser_vtable={.method_call=choose_call,.get_property=property};
static const GDBusInterfaceVTable manager_vtable={.method_call=manager_call};

static void lost(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus;
    Service *s=data;
    g_printerr("dirlane: could not own %s\n",name);
    s->code=2;
    g_main_loop_quit(s->loop);
}

int portal_serve(gboolean manager)
{
    GError *error=NULL;
    Service s={0};
    s.bus=g_bus_get_sync(G_BUS_TYPE_SESSION,NULL,&error);
    if (!s.bus) {
        g_printerr("dirlane: %s\n",error->message);
        g_error_free(error);
        return 2;
    }
    GDBusNodeInfo *info=g_dbus_node_info_new_for_xml(manager?manager_xml:chooser_xml,NULL);
    s.request=g_dbus_node_info_new_for_xml(request_xml,NULL);
    s.loop=g_main_loop_new(NULL,FALSE);
    s.registration=g_dbus_connection_register_object(s.bus,manager?FILE_PATH:PORTAL_PATH,info->interfaces[0],
                  manager?&manager_vtable:&chooser_vtable,&s,NULL,&error);
    if (!s.registration) {
        g_printerr("dirlane: %s\n",error->message);
        g_error_free(error);
        s.code=2;
    } else {
        guint name=g_bus_own_name_on_connection(s.bus,manager?FILE_MANAGER:PORTAL_NAME,G_BUS_NAME_OWNER_FLAGS_NONE,
                                               NULL,lost,&s,NULL);
        g_main_loop_run(s.loop);
        g_bus_unown_name(name);
        g_dbus_connection_unregister_object(s.bus,s.registration);
    }
    g_main_loop_unref(s.loop);
    g_dbus_node_info_unref(s.request);
    g_dbus_node_info_unref(info);
    g_object_unref(s.bus);
    return s.code;
}
