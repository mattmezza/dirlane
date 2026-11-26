#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *__real_g_getenv(const char *);

const char *__wrap_g_getenv(const char *name)
{
    /* Static GIO cannot load shared plugins. Keep these overrides inside the process. */
    if (!strcmp(name, "GIO_MODULE_DIR")) return "/dev/null";
    if (!strcmp(name, "GIO_EXTRA_MODULES")) return NULL;
    if (!strcmp(name, "GIO_USE_VFS")) return "local";
    const char *value = __real_g_getenv(name);
    if (!value && !strcmp(name, "GIO_LAUNCH_DESKTOP")) return "/proc/self/exe";
    return value;
}

int static_launch_desktop(int argc, char **argv)
{
    if (argc < 2) return 127;
    char pid[32];
    snprintf(pid, sizeof pid, "%ld", (long)getpid());
    if (setenv("GIO_LAUNCHED_DESKTOP_FILE_PID", pid, 1) == 0) execv(argv[1], argv + 1);
    perror(argv[1]);
    return 127;
}
