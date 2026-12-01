#include "dirlane.h"
#include "ipc.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef DIRLANE_VERSION
#define DIRLANE_VERSION "0.2.0"
#endif

const char *executable;
#ifdef DIRLANE_STATIC
int static_launch_desktop(int, char **);
#endif

static void help(void)
{
    puts("Dirlane — File manager and picker for X11\n"
         "\n"
         "Usage:\n"
         "  dirlane [--config FILE] [--new-window | --reuse] [DIRECTORY]\n"
         "  dirlane [--new-window] --reveal FILE...\n"
         "  dirlane [--new-window] --properties FILE...\n"
         "  dirlane pick [--from DIRECTORY] [--multiple] [--folder | --save NAME]\n"
         "               [--title TITLE] [--accept LABEL] [--glob PATTERN] [--mime TYPE]\n"
         "  dirlane ctl COMMAND [ARG...]\n"
         "  dirlane --socket | --version | --help\n"
         "\n"
         "Picker paths are NUL-terminated. Exit 1 denotes cancellation.\n"
         "Run dirlane ctl help for commands. Set [keys] in config.ini to rebind actions.");
}

static char *quoted(const char *text)
{
    if (!text) return g_strdup("null");
    char *valid=g_utf8_make_valid(text,-1);
    GString *json=g_string_new("\"");
    for (const unsigned char *p=(const unsigned char *)valid;*p;++p) {
        if (*p=='"'||*p=='\\') g_string_append_c(json,'\\');
        if (*p<32) g_string_append_printf(json,"\\u%04x",*p);
        else g_string_append_c(json,*p);
    }
    g_string_append_c(json,'"');
    g_free(valid);
    return g_string_free(json,FALSE);
}

static char *list_json(GPtrArray *paths)
{
    GString *json=g_string_new("[");
    for (guint i=0;i<paths->len;++i) {
        char *item=quoted(paths->pdata[i]);
        if (i) g_string_append_c(json,',');
        g_string_append(json,item);
        g_free(item);
    }
    g_string_append_c(json,']');
    return g_string_free(json,FALSE);
}

static char *status(App *app)
{
    GPtrArray *selected=model_selection(app);
    char *paths=list_json(selected);
    char *path=quoted(app->location),*pending=quoted(app->pending_location);
    char *notice=quoted(app->notice),*query=quoted(app->query);
    g_autofree char *free_bytes=app->free_known?g_strdup_printf("%" G_GUINT64_FORMAT,app->free_bytes):g_strdup("null");
    char *json=g_strdup_printf(
        "{\"location\":%s,\"pendingLocation\":%s,\"view\":\"%s\",\"sort\":\"%s\","
        "\"descending\":%s,\"zoom\":%d,\"hidden\":%s,\"showParent\":%s,\"thumbnails\":%s,\"inspector\":%s,"
        "\"autoInspector\":%s,\"sidebarWidth\":%d,\"inspectorWidth\":%d,"
        "\"query\":%s,\"visible\":%u,\"visibleBytes\":%" G_GUINT64_FORMAT ",\"freeBytes\":%s,"
        "\"selected\":%s,\"selectedBytes\":%" G_GUINT64_FORMAT ",\"busy\":%s,\"notice\":%s}",
        path,pending,view_names[app->view],column_names[app->sort],app->descending?"true":"false",
        app->zoom,app->hidden?"true":"false",app->show_parent?"true":"false",app->thumbs?"true":"false",
        app_show_inspector(app)?"true":"false",
        app->auto_inspector?"true":"false",app->sidebar_width,app->inspector_width,
        query,app->visible->len,app->visible_bytes,free_bytes,paths,model_selected_bytes(app),
        app->busy||app->job?"true":"false",notice);
    g_ptr_array_unref(selected);
    g_free(paths);g_free(path);g_free(pending);g_free(notice);g_free(query);
    return json;
}

static const char commands[]=
    "status | list [OFFSET [LIMIT]] | selection | focus | quit\n"
    "go DIRECTORY | reveal FILE... | properties FILE... | select FILE...\n"
    "search TEXT | view details|icons|compact|sequence|tree | sort COLUMN [asc|desc]\n"
    "action ACTION | favorite DIRECTORY [LABEL] | unfavorite DIRECTORY | favorites\n"
    "mkdir NAME | rename NEW_NAME [FILE] | restore | cancel\n"
    "bulk plan | bulk configure PREFIX SUFFIX START DIGITS RANDOM before|after|both|neither\n"
    "                          [keep-name|replace-name]\n"
    "bulk edit INDEX NEW_NAME | bulk apply\n"
    "copy-to FOLDER | move-to FOLDER | extract-to FOLDER | resolve skip|replace|keep-both";

static void reveal(App *app,int count,const char *const *args,gboolean properties)
{
    if (!count) return;
    if (count==1) {
        app_reveal(app,args[0],properties);
        return;
    }
    char *first=absolute(args[0],app->location);
    if (!first) return;
    char *parent=g_path_get_dirname(first);
    g_clear_pointer(&app->reveal_after,g_ptr_array_unref);
    app->reveal_after=g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(app->reveal_after,first);
    for (int i=1;i<count;++i) {
        char *path=absolute(args[i],app->location);
        if (!path) continue;
        char *base=g_path_get_dirname(path);
        if (!strcmp(base,parent)) g_ptr_array_add(app->reveal_after,path);
        else g_free(path);
        g_free(base);
    }
    if (properties) app->inspector=TRUE;
    model_load(app,parent,TRUE);
    g_free(parent);
}

static gboolean parse_int(const char *text, int low, int high, int *out)
{
    char *end;
    errno=0;
    long n=strtol(text,&end,10);
    if (errno||end==text||*end||n<low||n>high) return FALSE;
    *out=n;
    return TRUE;
}

static char *bulk_command(App *app,int argc,const char *const *argv,gboolean *ok)
{
    if (argc) {
        gboolean start=!app->bulk && (!strcmp(argv[0],"plan")||!strcmp(argv[0],"configure"));
        if (start) bulk_start(app);
        if (!app->bulk && start) {*ok=FALSE;return g_strdup("Select two or more items.");}
        if (app->bulk && !strcmp(argv[0],"plan") && argc==1) {
            GString *json=g_string_new("[");
            for (guint i=0;i<app->bulk->len&&json->len<14500;++i) {
                Rename *r=app->bulk->pdata[i];
                char *path=quoted(r->path),*name=quoted(r->name),*problem=quoted(r->problem);
                if (i) g_string_append_c(json,',');
                g_string_append_printf(json,"{\"path\":%s,\"name\":%s,\"problem\":%s}",path,name,problem);
                g_free(path);g_free(name);g_free(problem);
            }
            g_string_append_c(json,']');
            return g_string_free(json,FALSE);
        }
        if (app->bulk && !strcmp(argv[0],"configure")&&(argc==7||argc==8)) {
            int start_at,digits,random;
            gboolean before=!strcmp(argv[6],"before")||!strcmp(argv[6],"both");
            gboolean after=!strcmp(argv[6],"after")||!strcmp(argv[6],"both");
            gboolean keep_name=argc==7||!strcmp(argv[7],"keep-name");
            if (parse_int(argv[3],0,99999999,&start_at)&&parse_int(argv[4],0,12,&digits)&&
                parse_int(argv[5],0,24,&random)&&(before||after||!strcmp(argv[6],"neither"))&&
                (keep_name||!strcmp(argv[7],"replace-name"))) {
                if (app->field==BULK_EDIT) app_submit(app);
                BulkRules *rules=&app->bulk_rules;
                bulk_set_rule(rules,BULK_PREFIX,argv[1]);
                bulk_set_rule(rules,BULK_SUFFIX,argv[2]);
                rules->start=start_at; rules->digits=digits; rules->random=random;
                rules->before=before; rules->after=after; rules->keep_name=keep_name;
                for (guint i=0;i<app->bulk->len;++i) {
                    Rename *row=app->bulk->pdata[i];
                    g_clear_pointer(&row->custom,g_free);
                }
                bulk_rebuild(app,FALSE);
                return NULL;
            }
        }
        if (app->bulk && !strcmp(argv[0],"edit")&&argc==3) {
            int index;
            if (parse_int(argv[1],1,app->bulk->len,&index)) {
                if (app->field==BULK_EDIT) app_submit(app);
                bulk_set_name(app,index-1,argv[2]);
                return NULL;
            }
        }
        if (app->bulk && !strcmp(argv[0],"apply")&&argc==1) {
            if (!bulk_validate(app)) {*ok=FALSE;return g_strdup("Resolve conflicting names first.");}
            bulk_apply(app);
            return NULL;
        }
    }
    *ok=FALSE;
    return g_strdup("Invalid bulk rename command. Run dirlane ctl help.");
}

static gboolean direct_mkdir(App *app,const char *name,char **error)
{
    if (!app->location||!strcmp(app->location,TRASH)||!valid_name(name)) {
        *error=g_strdup("Enter a valid directory name.");
        return FALSE;
    }
    char *path=g_build_filename(app->location,name,NULL);
    gboolean ok=!g_mkdir(path,0777);
    if (ok) {
        g_free(app->selection_after);
        app->selection_after=g_strdup(path);
        model_refresh(app);
    } else *error=g_strdup(g_strerror(errno));
    g_free(path);
    return ok;
}

char *command(App *app,int argc,const char *const *argv,gboolean *success)
{
    *success=TRUE;
    if (!argc||!strcmp(argv[0],"help")) return g_strdup(commands);
    const char *verb=argv[0];
    if (!strcmp(verb,"status")&&argc==1) return status(app);
    if (!strcmp(verb,"selection")&&argc==1) {
        GPtrArray *selected=model_selection(app);
        char *json=list_json(selected);
        g_ptr_array_unref(selected);
        return json;
    }
    if (!strcmp(verb,"list")&&argc<=3) {
        int start=0,n=80;
        if ((argc>=2&&!parse_int(argv[1],0,G_MAXINT,&start))||
            (argc>=3&&!parse_int(argv[2],1,200,&n))) goto invalid;
        GString *json=g_string_new("[");
        for (guint i=start;i<app->visible->len&&i-(guint)start<(guint)n&&json->len<14000;++i) {
            Entry *e=app->visible->pdata[i];
            char *path=quoted(e->path),*uri=g_filename_to_uri(e->path,NULL,NULL),*name=quoted(e->label);
            char *q_uri=quoted(uri);
            if (i!=(guint)start) g_string_append_c(json,',');
            g_string_append_printf(json,"{\"path\":%s,\"uri\":%s,\"name\":%s,\"directory\":%s,\"size\":%" G_GUINT64_FORMAT "}",
                                   path,q_uri,name,e->directory?"true":"false",e->size);
            g_free(path);g_free(uri);g_free(q_uri);g_free(name);
        }
        g_string_append_c(json,']');
        return g_string_free(json,FALSE);
    }
    if (!strcmp(verb,"favorites")&&argc==1) {
        GString *json=g_string_new("[");
        for (guint i=0;i<app->favorites->len&&json->len<14000;++i) {
            Place *p=app->favorites->pdata[i];
            char *path=quoted(p->path),*name=quoted(p->label);
            if (i) g_string_append_c(json,',');
            g_string_append_printf(json,"{\"path\":%s,\"name\":%s}",path,name);
            g_free(path);g_free(name);
        }
        g_string_append_c(json,']');
        return g_string_free(json,FALSE);
    }
    if (!strcmp(verb,"action")&&argc==2) {
        for (int i=0;i<ACT_COUNT;++i)
            if (!strcmp(action_names[i],argv[1])) {app_action(app,i);return NULL;}
        goto invalid;
    }
    if (!strcmp(verb,"go")&&argc==2) {model_load(app,argv[1],TRUE);host_raise(app->host);return NULL;}
    if ((!strcmp(verb,"reveal")||!strcmp(verb,"properties"))&&argc>=2) {
        reveal(app,argc-1,argv+1,!strcmp(verb,"properties"));
        host_raise(app->host);
        return NULL;
    }
    if (!strcmp(verb,"select")&&argc>=2) {
        model_clear_selection(app);
        for (int i=1;i<argc;++i) {
            char *path=absolute(argv[i],app->location);
            if (path) model_select_path(app,path,i>1);
            g_free(path);
        }
        return NULL;
    }
    if (!strcmp(verb,"favorite")&&(argc==2||argc==3)) {
        state_favorite(app,argv[1],argc==3?argv[2]:NULL);return NULL;
    }
    if (!strcmp(verb,"unfavorite")&&argc==2) {
        if (!state_remove_favorite(app,argv[1])) {
            *success=FALSE;
            return g_strdup("Trash stays in Favorites.");
        }
        return NULL;
    }
    if (!strcmp(verb,"search")&&argc==2) {
        g_free(app->query);app->query=g_utf8_make_valid(argv[1],-1);
        app->data_scroll=0;model_filter(app);return NULL;
    }
    if (!strcmp(verb,"view")&&argc==2) {
        for (int i=0;i<VIEW_COUNT;++i) if (!strcmp(view_names[i],argv[1])) {app_action(app,ACT_DETAILS+i);return NULL;}
        goto invalid;
    }
    if (!strcmp(verb,"sort")&&(argc==2||argc==3)) {
        for (int i=0;i<COLUMN_COUNT;++i)
            if (!strcmp(column_names[i],argv[1])) {
                if (argc==3) {
                    if (strcmp(argv[2],"asc")&&strcmp(argv[2],"desc")) goto invalid;
                    app->sort=i;app->descending=!strcmp(argv[2],"desc");
                    model_filter(app);state_write(app,SAVE_SORT,NAME);
                } else model_sort(app,i);
                return NULL;
            }
        goto invalid;
    }
    if (!strcmp(verb,"mkdir")&&argc==2) {
        char *error=NULL;
        *success=direct_mkdir(app,argv[1],&error);
        return error;
    }
    if (!strcmp(verb,"rename")&&(argc==2||argc==3)) {
        Entry *current=model_single_selection(app);
        char *path=argc==3?absolute(argv[2],app->location):
                   current&&!current->parent?g_strdup(current->path):NULL;
        GError *error=NULL;
        char *result=NULL;
        if (!path) {*success=FALSE;return g_strdup("Select a file or pass a file path.");}
        *success=file_rename(path,argv[1],&result,&error);
        g_free(path);
        if (error) {
            char *text=g_strdup(error->message);
            g_error_free(error);
            return text;
        }
        g_free(app->selection_after);app->selection_after=result;
        model_refresh(app);
        return NULL;
    }
    if (!strcmp(verb,"restore")&&argc==1) {app_restore(app,model_selection(app));return NULL;}
    if (!strcmp(verb,"cancel")&&argc==1) {if (app->job) job_cancel(app);else app_escape(app);return NULL;}
    if (!strcmp(verb,"bulk")) return bulk_command(app,argc-1,argv+1,success);
    if ((!strcmp(verb,"copy-to")||!strcmp(verb,"move-to")||!strcmp(verb,"extract-to"))&&argc==2) {
        char *target=absolute(argv[1],app->location);
        if (!target||!g_file_test(target,G_FILE_TEST_IS_DIR)) {
            g_free(target);*success=FALSE;return g_strdup("Destination directory does not exist.");
        }
        if (!strcmp(verb,"extract-to")) app_archive(app,target,model_selection(app));
        else app_paste_paths(app,model_selection(app),!strcmp(verb,"move-to"),target);
        g_free(target);return NULL;
    }
    if (!strcmp(verb,"resolve")&&argc==2) {
        if (!strcmp(argv[1],"skip")) app_job_policy(app,SKIP);
        else if (!strcmp(argv[1],"keep-both")) app_job_policy(app,KEEP_BOTH);
        else if (!strcmp(argv[1],"replace")) app_job_policy(app,REPLACE);
        else goto invalid;
        return NULL;
    }
    if (!strcmp(verb,"focus")&&argc==1) {host_raise(app->host);return NULL;}
    if (!strcmp(verb,"quit")&&argc==1) {app_quit(app,0);return NULL;}
invalid:
    *success=FALSE;
    return g_strdup("Invalid command. Run dirlane ctl help.");
}

static int options_error(const char *option)
{
    g_printerr("dirlane: invalid or incomplete option '%s' (see --help)\n",option);
    return 2;
}

static gboolean pick_options(Pick *p,int argc,const char *const *argv)
{
    p->mode=OPEN_FILE;
    p->modal=TRUE;
    gboolean have_filter=FALSE;
    GVariantBuilder rules;
    g_variant_builder_init(&rules,G_VARIANT_TYPE("a(us)"));
    for (int i=0;i<argc;++i) {
        const char *s=argv[i];
        if (!strcmp(s,"--multiple")) {p->multiple=TRUE;continue;}
        if (!strcmp(s,"--folder")) {p->mode=OPEN_FOLDER;continue;}
        if (!strcmp(s,"--extract-folder")) {p->mode=EXTRACT_FOLDER;continue;}
        if (!strcmp(s,"--non-modal")) {p->modal=FALSE;continue;}
        if (i+1>=argc) goto bad;
        const char *value=argv[i+1];
        char **target=NULL;
        if (!strcmp(s,"--from")) target=&p->location;
        else if (!strcmp(s,"--title")) target=&p->title;
        else if (!strcmp(s,"--accept")) target=&p->accept;
        else if (!strcmp(s,"--parent")) target=&p->parent;
        else if (!strcmp(s,"--save")) {p->mode=SAVE_FILE;target=&p->name;}
        else if (!strcmp(s,"--glob")||!strcmp(s,"--mime")) {
            g_variant_builder_add(&rules,"(us)",!strcmp(s,"--mime")?1u:0u,value);
            have_filter=TRUE;
        } else goto bad;
        if (target) {*target=g_strdup(value);}
        ++i;
    }
    if (have_filter) {
        GVariantBuilder filters;
        g_variant_builder_init(&filters,G_VARIANT_TYPE("a(sa(us))"));
        g_variant_builder_add(&filters,"(s@a(us))","Matching files",g_variant_builder_end(&rules));
        p->filters=g_variant_ref_sink(g_variant_builder_end(&filters));
    } else g_variant_builder_clear(&rules);
    if (!p->title) p->title=g_strdup(p->mode==SAVE_FILE?"Save File":
                              p->mode==OPEN_FOLDER||p->mode==EXTRACT_FOLDER?"Select Folder":"Open File");
    if (!p->accept) p->accept=g_strdup(p->mode==SAVE_FILE?"Save":
                                p->mode==OPEN_FOLDER||p->mode==EXTRACT_FOLDER?"Select":"Open");
    return TRUE;
bad:
    g_variant_builder_clear(&rules);
    return FALSE;
}

static int control(int argc,const char *const *argv)
{
    if (!argc||!strcmp(argv[0],"help")) {puts(commands);return 0;}
    Ipc ipc;
    if (ipc_init(&ipc)) {
        int rc=ipc_send(&ipc,argc,argv);
        if (rc>=0) return rc;
    }
    g_printerr("dirlane: no Dirlane window is accepting commands on this display\n");
    return 2;
}

int main(int argc,char **argv)
{
#ifdef DIRLANE_STATIC
    if (!strcmp(argv[0],"/proc/self/exe")) return static_launch_desktop(argc,argv);
#endif
    setlocale(LC_ALL,"");
    char *self=g_file_read_link("/proc/self/exe",NULL);
    executable=self?self:argv[0];
    App app={0};
    const char *config=NULL;
    enum { WINDOW_DEFAULT, WINDOW_NEW, WINDOW_REUSE } window_mode=WINDOW_DEFAULT;
    int at=1;
    for (;at<argc;++at) {
        if (!strcmp(argv[at],"--new-window")) window_mode=WINDOW_NEW;
        else if (!strcmp(argv[at],"--reuse")) window_mode=WINDOW_REUSE;
        else if (!strcmp(argv[at],"--config")&&at+1<argc) config=argv[++at];
        else break;
    }
    const char *first=at<argc?argv[at]:NULL;
    if (first&&(!strcmp(first,"--help")||!strcmp(first,"-h"))) {help();g_free(self);return 0;}
    if (first&&!strcmp(first,"--version")) {puts("dirlane " DIRLANE_VERSION);g_free(self);return 0;}
    if (first&&(!strcmp(first,"--portal-service")||!strcmp(first,"--file-manager"))) {
        int rc=portal_serve(!strcmp(first,"--file-manager"));g_free(self);return rc;
    }
    if (first&&!strcmp(first,"ctl")) {int rc=control(argc-at-1,(const char *const *)(argv+at+1));g_free(self);return rc;}
    if (first&&!strcmp(first,"--socket")) {
        Ipc ipc;
        gboolean ok=ipc_init(&ipc);
        if (ok) puts(ipc.path);
        g_free(self);
        return ok?0:2;
    }

    gboolean reveal_file=first&&(!strcmp(first,"--reveal")||!strcmp(first,"--properties"));
    gboolean properties=first&&!strcmp(first,"--properties");
    if (reveal_file&&at+1>=argc) {g_free(self);return options_error(first);}
    gboolean is_picker=first&&(!strcmp(first,"pick")||!strcmp(first,"--portal-pick"));
    if (first&&first[0]=='-'&&!reveal_file&&!is_picker&&strcmp(first,"--")) {
        g_free(self);return options_error(first);
    }
    if (first&&!strcmp(first,"--")) first=++at<argc?argv[at]:NULL;
    char *folder=first&&!reveal_file&&!is_picker?absolute(first,NULL):NULL;
    char **files=NULL;
    if (reveal_file) {
        files=g_new0(char *,argc-at);
        for (int i=at+1;i<argc;++i) files[i-at-1]=absolute(argv[i],NULL);
    }
    if (!is_picker&&!config&&(window_mode==WINDOW_REUSE||(window_mode==WINDOW_DEFAULT&&reveal_file))) {
        Ipc ipc;
        if (ipc_init(&ipc)) {
            GPtrArray *args=g_ptr_array_new();
            g_ptr_array_add(args,(void *)(reveal_file?properties?"properties":"reveal":folder?"go":"focus"));
            if (folder) g_ptr_array_add(args,folder);
            if (files) for (char **f=files;*f;++f) g_ptr_array_add(args,*f);
            int rc=ipc_send(&ipc,args->len,(const char *const *)args->pdata);
            g_ptr_array_unref(args);
            if (rc>=0) {g_strfreev(files);g_free(folder);g_free(self);return rc;}
        }
    }
    if (is_picker) {
        char *error=NULL;
        app.portal_result=!strcmp(first,"--portal-pick");
        gboolean ok=app.portal_result ?
            at+2==argc&&pick_from_variant(&app.pick,argv[at+1],&error) :
            pick_options(&app.pick,argc-at-1,(const char *const *)(argv+at+1));
        if (!ok) {
            if (error) g_printerr("dirlane: %s\n",error);
            g_free(error);pick_clear(&app.pick);g_free(self);
            return options_error(first);
        }
    }
    app.config_path=config?absolute(config,NULL):NULL;
    settings_init(&app.config,app.config_path);
    model_init(&app);
    if (reveal_file&&files&&*files) reveal(&app,g_strv_length(files),(const char *const *)files,properties);
    else {
        const char *location=app.pick.location?app.pick.location:folder?folder:app.config.home;
        model_load(&app,location,TRUE);
    }
    int rc=host_run(&app,app.pick.mode==BROWSE);
    app.quitting=TRUE;
    if (app.pick.mode!=BROWSE&&!rc) {pick_result(&app);rc=app.result;}
    model_clear(&app);
    settings_clear(&app.config);
    pick_clear(&app.pick);
    g_strfreev(files);g_free(folder);g_free(self);
    return rc;
}
