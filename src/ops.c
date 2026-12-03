#include "dirlane.h"

#include <dirent.h>

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

static gboolean io_error(GError **error, const char *path)
{
    int n = errno;
    char *name = display_name(path);
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(n), "%s: %s", name, g_strerror(n));
    g_free(name);
    return FALSE;
}

static gboolean path_exists(const char *path)
{
    struct stat st;
    return g_lstat(path, &st) == 0;
}

gboolean valid_name(const char *name)
{
    return name && *name && strlen(name) <= 255 && strcmp(name, ".") &&
           strcmp(name, "..") && !strchr(name, '/');
}

static gboolean move_to(const char *from, const char *to, GCancellable *cancel, GError **error)
{
    GFile *source = g_file_new_for_path(from);
    GFile *target = g_file_new_for_path(to);
    gboolean ok = g_file_move(source, target, G_FILE_COPY_NOFOLLOW_SYMLINKS |
                              G_FILE_COPY_NO_FALLBACK_FOR_MOVE, cancel, NULL, NULL, error);
    g_object_unref(source);
    g_object_unref(target);
    return ok;
}

gboolean file_rename(const char *path, const char *name, char **result, GError **error)
{
    if (!valid_name(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Enter a valid file name.");
        return FALSE;
    }
    char *parent = g_path_get_dirname(path);
    char *target = g_build_filename(parent, name, NULL);
    g_free(parent);
    gboolean ok = !strcmp(path, target) || move_to(path, target, NULL, error);
    if (ok && result) *result = target;
    else g_free(target);
    return ok;
}

static gboolean copy_tree(Job *, const char *, const char *, GError **);

static gboolean delete_tree(const char *path, GError **error)
{
    struct stat st;
    if (g_lstat(path, &st)) return errno == ENOENT || io_error(error, path);
    if (!S_ISDIR(st.st_mode)) return g_unlink(path) == 0 || io_error(error, path);
    GDir *dir = g_dir_open(path, 0, error);
    if (!dir) return FALSE;
    const char *name;
    gboolean ok = TRUE;
    while (ok && (name = g_dir_read_name(dir))) {
        char *child = g_build_filename(path, name, NULL);
        ok = delete_tree(child, error);
        g_free(child);
    }
    g_dir_close(dir);
    return ok && (g_rmdir(path) == 0 || io_error(error, path));
}

static gboolean same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static gboolean purge_at(int parent, const char *name, const struct stat *expected,
                         dev_t device, GCancellable *cancel, GError **error)
{
    if (g_cancellable_set_error_if_cancelled(cancel, error)) return FALSE;
    struct stat st;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW)) return io_error(error, name);
    if (st.st_dev != device || (expected && !same_file(expected, &st))) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s changed or is a mount point.", name);
        return FALSE;
    }
    gboolean directory = S_ISDIR(st.st_mode);
    if (directory) {
        int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return io_error(error, name);
        struct stat opened;
        if (fstat(fd, &opened) || !same_file(&st, &opened)) {
            close(fd);
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s changed before deletion.", name);
            return FALSE;
        }
        DIR *dir = fdopendir(fd);
        if (!dir) {
            int saved = errno;
            close(fd);
            errno = saved;
            return io_error(error, name);
        }
        gboolean ok = TRUE;
        while (ok) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) {
                if (errno) ok = io_error(error, name);
                break;
            }
            if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                ok = purge_at(fd, entry->d_name, NULL, device, cancel, error);
        }
        closedir(dir);
        if (!ok) return FALSE;
    }
    struct stat current;
    if (fstatat(parent, name, &current, AT_SYMLINK_NOFOLLOW)) return io_error(error, name);
    if (!same_file(&st, &current)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s changed before deletion.", name);
        return FALSE;
    }
    return unlinkat(parent, name, directory ? AT_REMOVEDIR : 0) == 0 || io_error(error, name);
}

void trash_item_free(gpointer data)
{
    TrashItem *item = data;
    g_free(item->info);
    g_free(item);
}

static gboolean purge(Job *job, guint index, const char *path, GError **error)
{
    const TrashItem *item = job->purge->pdata[index];
    g_autofree char *files = g_path_get_dirname(path);
    g_autofree char *base = g_path_get_dirname(files);
    g_autofree char *name = g_path_get_basename(path);
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int root = open(base, flags);
    if (root < 0) return io_error(error, base);
    int payloads = openat(root, "files", flags);
    int records = openat(root, "info", flags);
    gboolean ok = FALSE;
    struct stat payload_dir, records_dir, st;
    if (payloads < 0 || records < 0 || fstat(payloads, &payload_dir) ||
        fstat(records, &records_dir) || payload_dir.st_uid != getuid() || records_dir.st_uid != getuid()) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not verify the Trash folders.");
    } else if (fstatat(payloads, name, &st, AT_SYMLINK_NOFOLLOW)) {
        io_error(error, path);
    } else if ((guint64)st.st_ino != item->inode || (guint32)st.st_dev != item->device) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s changed before deletion.", name);
    } else {
        g_autofree char *record = g_path_get_basename(item->info);
        struct stat original_info;
        gboolean had_info = !fstatat(records, record, &original_info, AT_SYMLINK_NOFOLLOW);
        ok = purge_at(payloads, name, &st, payload_dir.st_dev, job->cancel, error);
        struct stat current_info, replacement;
        if (ok && had_info && fstatat(payloads, name, &replacement, AT_SYMLINK_NOFOLLOW) && errno == ENOENT &&
            !fstatat(records, record, &current_info, AT_SYMLINK_NOFOLLOW) &&
            same_file(&original_info, &current_info) && unlinkat(records, record, 0) && errno != ENOENT)
            ok = io_error(error, item->info);
    }
    if (payloads >= 0) close(payloads);
    if (records >= 0) close(records);
    close(root);
    return ok;
}

typedef struct {
    Job *job;
    goffset last;
} Transfer;

static void transfer_progress(goffset current, goffset total, gpointer data)
{
    (void)total;
    Transfer *progress = data;
    if (current <= progress->last) return;
    g_mutex_lock(&progress->job->lock);
    progress->job->bytes += current - progress->last;
    g_mutex_unlock(&progress->job->lock);
    progress->last = current;
}

static gboolean copy_tree(Job *job, const char *from, const char *to, GError **error)
{
    if (g_cancellable_set_error_if_cancelled(job->cancel, error)) return FALSE;
    struct stat st;
    if (g_lstat(from, &st)) return io_error(error, from);
    if (!S_ISDIR(st.st_mode)) {
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Special files cannot be copied.");
            return FALSE;
        }
        GFile *source = g_file_new_for_path(from), *target = g_file_new_for_path(to);
        Transfer transfer = {.job = job};
        gboolean ok = g_file_copy(source, target, G_FILE_COPY_NOFOLLOW_SYMLINKS |
                                  G_FILE_COPY_ALL_METADATA, job->cancel, transfer_progress, &transfer, error);
        g_object_unref(source); g_object_unref(target);
        return ok;
    }
    GDir *dir = g_dir_open(from, 0, error);
    if (!dir) return FALSE;
    gboolean ok = g_mkdir(to, 0700) == 0 || io_error(error, to);
    const char *name;
    while (ok && (name = g_dir_read_name(dir))) {
        char *source = g_build_filename(from, name, NULL);
        char *target = g_build_filename(to, name, NULL);
        ok = copy_tree(job, source, target, error);
        g_free(source); g_free(target);
    }
    g_dir_close(dir);
    if (ok) {
        struct timespec times[] = {st.st_atim, st.st_mtim};
        ok = (utimensat(AT_FDCWD, to, times, 0) == 0 && g_chmod(to, st.st_mode & 0777) == 0) ||
             io_error(error, to);
    }
    return ok;
}

static void separate_name(const char *name, const char **extension, gsize *stem)
{
    const char *suffix = strrchr(name, '.');
    *extension = suffix && suffix != name ? suffix : name + strlen(name);
    *stem = *extension - name;
}

static char *unique_destination(const char *path)
{
    char *base = g_path_get_basename(path), *dir = g_path_get_dirname(path);
    const char *extension;
    gsize stem;
    separate_name(base, &extension, &stem);
    char *out = NULL;
    for (unsigned n = 2; n < 100000; ++n) {
        char *label = g_strdup_printf("%.*s (%u)%s", (int)MIN(stem, 228), base, n, extension);
        out = g_build_filename(dir, label, NULL);
        g_free(label);
        if (!path_exists(out)) break;
        g_clear_pointer(&out, g_free);
    }
    g_free(base); g_free(dir);
    return out;
}

static char *stage_dir(const char *parent, GError **error)
{
    char *path = g_build_filename(parent, ".dirlane-XXXXXX", NULL);
    if (g_mkdtemp_full(path, 0700)) return path;
    io_error(error, parent);
    g_free(path);
    return NULL;
}

static gboolean install_entry(Job *job, const char *from, const char *wanted, gboolean move, GError **error)
{
    char *target = g_strdup(wanted);
    char *parent = g_path_get_dirname(wanted);
    char *source_dir = g_path_get_dirname(from);
    char *base = g_path_get_basename(from);
    char *real_parent = realpath(parent, NULL);
    char *real_source_dir = realpath(source_dir, NULL);
    char *real_from = real_source_dir ? g_build_filename(real_source_dir, base, NULL) : g_strdup(from);
    char *real_to = real_parent ? g_build_filename(real_parent, strrchr(wanted, '/') + 1, NULL) : g_strdup(wanted);
    struct stat st, other;
    gboolean exists = path_exists(target);
    gboolean same = !strcmp(real_from, real_to) ||
                    (exists && !g_lstat(from, &st) && !g_lstat(target, &other) &&
                     st.st_ino == other.st_ino && st.st_dev == other.st_dev);
    gboolean inside = g_str_has_prefix(real_to, real_from) && real_to[strlen(real_from)] == '/' &&
                      !g_lstat(from, &st) && S_ISDIR(st.st_mode);
    g_free(source_dir); g_free(base); free(real_parent); free(real_source_dir);
    g_free(real_from); g_free(real_to);

    gboolean ok = FALSE;
    char *stage = NULL, *copied = NULL, *backup = NULL;
    gboolean moved_backup = FALSE;
    if (move && same) { ok = TRUE; goto done; }
    if (inside || (same && job->conflict != KEEP_BOTH)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE,
                            "A file or folder cannot be copied onto itself.");
        goto done;
    }
    if (exists && job->conflict == SKIP) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "Destination already exists.");
        goto done;
    }
    if (exists && job->conflict == KEEP_BOTH) {
        g_free(target);
        target = unique_destination(wanted);
        if (!target) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "No free destination name.");
            goto done;
        }
        exists = FALSE;
    }
    if (move && !exists) {
        GError *move_error = NULL;
        if (move_to(from, target, job->cancel, &move_error)) {
            ok = TRUE;
            goto done;
        }
        if (!g_error_matches(move_error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) &&
            !g_error_matches(move_error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE)) {
            g_propagate_error(error, move_error);
            goto done;
        }
        g_clear_error(&move_error);
    }
    stage = stage_dir(parent, error);
    if (!stage) goto done;
    copied = g_build_filename(stage, "incoming", NULL);
    backup = g_build_filename(stage, "previous", NULL);
    if (!copy_tree(job, from, copied, error) ||
        g_cancellable_set_error_if_cancelled(job->cancel, error)) goto done;
    if (exists && job->conflict == REPLACE) {
        if (!move_to(target, backup, NULL, error)) goto done;
        moved_backup = TRUE;
    }
    ok = move_to(copied, target, NULL, error);
    if (!ok && moved_backup) {
        if (!move_to(backup, target, NULL, NULL)) {
            g_clear_error(error);
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "The previous destination is still at %s. Restore it manually.", backup);
            g_clear_pointer(&stage, g_free);
        }
    }
    if (ok && move) ok = delete_tree(from, error);
done:
    if (stage && !delete_tree(stage, NULL) && ok) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The change was applied; temporary files remain at %s.", stage);
        ok = FALSE;
    }
    g_free(stage); g_free(copied); g_free(backup);
    g_free(parent); g_free(target);
    return ok;
}

gboolean archive_supported(const char *path)
{
    char *lower = g_ascii_strdown(path, -1);
    gboolean ok = g_str_has_suffix(lower, ".tar") || g_str_has_suffix(lower, ".tgz") ||
                  g_str_has_suffix(lower, ".gz") || g_str_has_suffix(lower, ".zip");
    g_free(lower);
    return ok;
}

static char **archive_parts(const char *path)
{
    if (!path || path[0] == '/' || strchr(path, '\\')) return NULL;
    char **parts = g_strsplit(path, "/", -1);
    if (g_strv_contains((const char *const *)parts, "..")) {
        g_strfreev(parts);
        return NULL;
    }
    return parts;
}

static int archive_parent(int root, char **parts, const char **name)
{
    int dir = dup(root);
    *name = NULL;
    for (char **item = parts; *item; ++item) {
        if (!**item || !strcmp(*item, ".")) continue;
        if (*name) {
            if (mkdirat(dir, *name, 0755) && errno != EEXIST) {
                close(dir);
                return -1;
            }
            int child = openat(dir, *name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            close(dir);
            if (child < 0) return -1;
            dir = child;
        }
        *name = *item;
    }
    return dir;
}

static gboolean archive_payload(Job *job, struct archive *input, int out, const char *name, GError **error)
{
    unsigned char block[65536];
    la_ssize_t n;
    while ((n = archive_read_data(input, block, sizeof block)) > 0) {
        if (g_cancellable_set_error_if_cancelled(job->cancel, error)) return FALSE;
        for (la_ssize_t offset = 0; offset < n;) {
            ssize_t written = write(out, block + offset, n - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return io_error(error, name);
            offset += written;
        }
        g_mutex_lock(&job->lock);
        job->bytes += n;
        g_mutex_unlock(&job->lock);
    }
    if (n < 0) g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", archive_error_string(input));
    return n >= 0;
}

static gboolean extract_entry(Job *job, struct archive *input, struct archive_entry *entry,
                              int root, const char *path, GError **error)
{
    char **parts = archive_parts(path);
    if (!parts) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Archive contains an unsafe path.");
        return FALSE;
    }
    const char *name;
    int parent = archive_parent(root, parts, &name);
    gboolean ok = FALSE;
    if (parent < 0) {
        io_error(error, path);
    } else if (!name) {
        ok = archive_entry_filetype(entry) == AE_IFDIR;
    } else if (archive_entry_hardlink(entry)) {
        char **target = archive_parts(archive_entry_hardlink(entry));
        if (target) {
            const char *leaf;
            int source = archive_parent(root, target, &leaf);
            struct stat st;
            ok = source >= 0 && leaf && !fstatat(source, leaf, &st, AT_SYMLINK_NOFOLLOW) &&
                 S_ISREG(st.st_mode) && linkat(source, leaf, parent, name, 0) == 0;
            if (source >= 0) close(source);
            g_strfreev(target);
        }
        if (!ok) g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Archive contains an invalid hard link.");
    } else if (archive_entry_filetype(entry) == AE_IFDIR) {
        struct stat st;
        ok = mkdirat(parent, name, 0755) == 0 || (errno == EEXIST &&
             fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode));
        if (!ok) io_error(error, path);
    } else if (archive_entry_filetype(entry) == AE_IFLNK) {
        const char *target = archive_entry_symlink(entry);
        char **target_parts = archive_parts(target);
        if (target_parts) {
            ok = symlinkat(target, parent, name) == 0;
            if (!ok) io_error(error, path);
            g_strfreev(target_parts);
        } else {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Archive contains an unsafe symbolic link.");
        }
    } else if (archive_entry_filetype(entry) == AE_IFREG) {
        mode_t mode = archive_entry_perm(entry) & 0777;
        int fd = openat(parent, name, O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_WRONLY,
                        mode ? (mode | 0600) : 0644);
        if (fd < 0) io_error(error, path);
        else {
            ok = archive_payload(job, input, fd, path, error);
            struct timespec time[2] = {{.tv_nsec = UTIME_OMIT}, {archive_entry_mtime(entry), archive_entry_mtime_nsec(entry)}};
            if (ok && archive_entry_mtime_is_set(entry)) futimens(fd, time);
            if (close(fd) != 0 && ok) ok = io_error(error, path);
        }
    } else {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Archive contains a special file.");
    }
    if (!ok && !*error)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Archive entry has no file name.");
    if (parent >= 0) close(parent);
    g_strfreev(parts);
    return ok;
}

static gboolean extract(Job *job, const char *path, GError **error)
{
    if (!archive_supported(path)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Choose a ZIP, TAR, or gzip archive.");
        return FALSE;
    }
    char *stage = stage_dir(job->target, error);
    if (!stage) return FALSE;
    struct archive *input = archive_read_new();
    archive_read_support_filter_gzip(input);
    archive_read_support_format_tar(input);
    archive_read_support_format_zip(input);
    char *lower = g_ascii_strdown(path, -1);
    gboolean raw = g_str_has_suffix(lower, ".gz") && !g_str_has_suffix(lower, ".tar.gz");
    if (raw) archive_read_support_format_raw(input);
    g_free(lower);
    int root = open(stage, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    gboolean ok = root >= 0;
    if (!ok) io_error(error, stage);
    if (ok && archive_read_open_filename(input, path, 65536) != ARCHIVE_OK) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", archive_error_string(input));
        ok = FALSE;
    }
    int status = ARCHIVE_EOF;
    struct archive_entry *entry;
    while (ok && (status = archive_read_next_header(input, &entry)) == ARCHIVE_OK) {
        char *raw_name = NULL;
        if (archive_format(input) == ARCHIVE_FORMAT_RAW) {
            raw_name = g_path_get_basename(path);
            raw_name[strlen(raw_name) - 3] = 0;
        }
        ok = !g_cancellable_set_error_if_cancelled(job->cancel, error) &&
             extract_entry(job, input, entry, root, raw_name ? raw_name : archive_entry_pathname(entry), error);
        g_free(raw_name);
    }
    if (ok && status != ARCHIVE_EOF) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s", archive_error_string(input));
        ok = FALSE;
    }
    if (root >= 0) close(root);
    archive_read_free(input);
    if (ok) {
        GDir *dir = g_dir_open(stage, 0, error);
        ok = dir != NULL;
        const char *name;
        while (ok && (name = g_dir_read_name(dir))) {
            char *from = g_build_filename(stage, name, NULL);
            char *to = g_build_filename(job->target, name, NULL);
            ok = install_entry(job, from, to, TRUE, error);
            g_free(from); g_free(to);
        }
        if (dir) g_dir_close(dir);
    }
    delete_tree(stage, NULL);
    g_free(stage);
    return ok;
}

static gboolean zip_error(struct archive *zip, GError **error)
{
    const char *message = archive_error_string(zip);
    g_autofree char *text = g_utf8_make_valid(message ? message : "Could not write the ZIP archive.", -1);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, text);
    return FALSE;
}

static gboolean zip_payload(Job *job, struct archive *zip, int fd, off_t left,
                            const char *member, GError **error)
{
    unsigned char block[65536];
    while (left > 0) {
        if (g_cancellable_set_error_if_cancelled(job->cancel, error)) return FALSE;
        ssize_t n = read(fd, block, MIN(left, (off_t)sizeof block));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return io_error(error, member);
        if (!n) {
            g_autofree char *name = display_name(member);
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s changed while being zipped.", name);
            return FALSE;
        }
        if (archive_write_data(zip, block, n) != n) return zip_error(zip, error);
        g_mutex_lock(&job->lock);
        job->bytes += n;
        g_mutex_unlock(&job->lock);
        left -= n;
    }
    return TRUE;
}

static gboolean zip_entry(Job *job, struct archive *zip, int parent, const char *name,
                          const char *member, GError **error);

static gboolean zip_children(Job *job, struct archive *zip, int fd, const char *member, GError **error)
{
    DIR *dir = fdopendir(fd);
    if (!dir) {
        io_error(error, member);
        close(fd);
        return FALSE;
    }
    gboolean ok = TRUE;
    while (ok) {
        errno = 0;
        struct dirent *child = readdir(dir);
        if (!child) {
            if (errno) ok = io_error(error, member);
            break;
        }
        if (!strcmp(child->d_name, ".") || !strcmp(child->d_name, "..")) continue;
        g_autofree char *path = g_build_filename(member, child->d_name, NULL);
        ok = zip_entry(job, zip, fd, child->d_name, path, error);
    }
    closedir(dir);
    return ok;
}

static gboolean zip_entry(Job *job, struct archive *zip, int parent, const char *name,
                          const char *member, GError **error)
{
    if (g_cancellable_set_error_if_cancelled(job->cancel, error)) return FALSE;
    struct stat st;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW)) return io_error(error, member);
    gboolean directory = S_ISDIR(st.st_mode), regular = S_ISREG(st.st_mode);
    if (strchr(member, '\\') || (g_ascii_isalpha(member[0]) && member[1] == ':') ||
        strlen(member) + directory > UINT16_MAX || (!directory && !regular && !S_ISLNK(st.st_mode))) {
        g_autofree char *label = display_name(member);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s cannot be added to a ZIP archive.", label);
        return FALSE;
    }
    int fd = -1;
    char link[PATH_MAX + 1];
    if (directory || regular) {
        fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (directory ? O_DIRECTORY : O_NONBLOCK));
        if (fd < 0) return io_error(error, member);
        struct stat opened;
        if (fstat(fd, &opened) || !same_file(&st, &opened)) {
            close(fd);
            g_autofree char *label = display_name(member);
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s changed before it could be zipped.", label);
            return FALSE;
        }
        st = opened;
    } else {
        ssize_t n = readlinkat(parent, name, link, sizeof link - 1);
        if (n < 0) return io_error(error, member);
        link[n] = '\0';
    }
    struct archive_entry *entry = archive_entry_new();
    archive_entry_copy_stat(entry, &st);
    archive_entry_set_pathname(entry, member);
    archive_entry_set_size(entry, regular ? st.st_size : 0);
    if (fd < 0) archive_entry_set_symlink(entry, link);
    gboolean ok = archive_write_header(zip, entry) == ARCHIVE_OK || zip_error(zip, error);
    archive_entry_free(entry);
    if (ok && regular) ok = zip_payload(job, zip, fd, st.st_size, member, error);
    if (ok && archive_write_finish_entry(zip) != ARCHIVE_OK) ok = zip_error(zip, error);
    if (ok && directory) return zip_children(job, zip, fd, member, error);
    if (fd >= 0) close(fd);
    return ok;
}

static char *zip_directory(GPtrArray *paths)
{
    char *directory = g_path_get_dirname(paths->pdata[0]);
    for (guint i = 1; i < paths->len; ++i) {
        const char *path = paths->pdata[i];
        while (strcmp(directory, "/") && (!g_str_has_prefix(path, directory) || path[strlen(directory)] != '/')) {
            char *parent = g_path_get_dirname(directory);
            g_free(directory);
            directory = parent;
        }
    }
    return directory;
}

static gboolean zip_selected_parent(GHashTable *selected, const char *name)
{
    g_autofree char *parent = g_strdup(name);
    for (char *slash; (slash = strrchr(parent, '/'));) {
        *slash = '\0';
        if (g_hash_table_contains(selected, parent)) return TRUE;
    }
    return FALSE;
}

static void job_current(Job *job, const char *path)
{
    g_mutex_lock(&job->lock);
    g_free(job->current);
    job->current = g_filename_display_basename(path);
    g_mutex_unlock(&job->lock);
}

static gboolean zip_selection(Job *job, GError **error)
{
    g_autofree char *directory = zip_directory(job->paths);
    g_autofree char *stage = stage_dir(directory, error);
    if (!stage) return FALSE;
    g_autofree char *staged = g_build_filename(stage, "Archive.zip", NULL);
    g_autofree char *wanted = g_build_filename(directory, "Archive.zip", NULL);
    g_autofree char *target = g_strdup(wanted);
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    gboolean ok = root >= 0 || io_error(error, directory);
    int output = ok ? g_open(staged, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666) : -1;
    if (ok && output < 0) ok = io_error(error, staged);
    struct archive *zip = archive_write_new();
    if (ok && (archive_write_set_format_zip(zip) != ARCHIVE_OK ||
               archive_write_open_fd(zip, output) != ARCHIVE_OK)) ok = zip_error(zip, error);
    gsize offset = strlen(directory) + (directory[1] != '\0');
    g_autoptr(GHashTable) selected = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < job->paths->len; ++i)
        g_hash_table_add(selected, (char *)job->paths->pdata[i] + offset);
    for (guint i = 0; ok && i < job->paths->len; ++i) {
        const char *member = (const char *)job->paths->pdata[i] + offset;
        if (zip_selected_parent(selected, member)) continue;
        job_current(job, member);
        ok = zip_entry(job, zip, root, member, member, error);
    }
    if (root >= 0) close(root);
    if (ok) ok = archive_write_close(zip) == ARCHIVE_OK || zip_error(zip, error);
    else archive_write_fail(zip);
    archive_write_free(zip);
    if (output >= 0 && close(output) && ok) ok = io_error(error, staged);

    while (ok) {
        if (g_cancellable_set_error_if_cancelled(job->cancel, error)) { ok = FALSE; break; }
        if (syscall(SYS_renameat2, AT_FDCWD, staged, AT_FDCWD, target, RENAME_NOREPLACE) == 0) {
            job_current(job, target);
            break;
        }
        if (errno != EEXIST) { ok = io_error(error, target); break; }
        g_free(target);
        target = unique_destination(wanted);
        if (!target) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "No free name for the ZIP archive.");
            ok = FALSE;
        }
    }
    delete_tree(stage, NULL);
    return ok;
}

Rename *rename_new(const char *path, const char *name)
{
    Rename *r = g_new0(Rename, 1);
    r->path = g_strdup(path);
    r->name = g_strdup(name);
    r->source_name = g_filename_display_basename(path);
    return r;
}

void rename_free(gpointer data)
{
    Rename *r = data;
    g_free(r->path); g_free(r->name); g_free(r->source_name);
    g_free(r->random); g_free(r->problem); g_free(r->custom); g_free(r);
}

static gboolean rename_plan(GPtrArray *plan, gboolean mark)
{
    GHashTable *sources = g_hash_table_new(g_str_hash, g_str_equal);
    GHashTable *names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gboolean ok = TRUE;
    for (guint i = 0; i < plan->len; ++i) g_hash_table_add(sources, ((Rename *)plan->pdata[i])->path);
    for (guint i = 0; i < plan->len; ++i) {
        Rename *r = plan->pdata[i];
        char *local = g_filename_from_utf8(r->name, -1, NULL, NULL, NULL);
        char *dir = g_path_get_dirname(r->path);
        char *target = local ? g_build_filename(dir, local, NULL) : NULL;
        const char *issue = NULL;
        if (!valid_name(local)) issue = "Invalid name";
        else if (!g_hash_table_add(names, g_strdup(target))) issue = "Duplicate name";
        else if (!g_hash_table_contains(sources, target) && path_exists(target)) issue = "Already exists";
        if (mark) {
            g_free(r->problem);
            r->problem = g_strdup(issue);
        }
        if (issue) ok = FALSE;
        g_free(target); g_free(local); g_free(dir);
    }
    g_hash_table_unref(names);
    g_hash_table_unref(sources);
    return ok;
}

static gboolean apply_plan(Job *job, GError **error)
{
    GPtrArray *plan = job->rename;
    if (!rename_plan(plan, FALSE)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "A planned name conflicts with an existing item.");
        return FALSE;
    }
    char *dir = g_path_get_dirname(((Rename *)plan->pdata[0])->path);
    char *stage = stage_dir(dir, error);
    g_free(dir);
    if (!stage) return FALSE;
    char **temporary = g_new0(char *, plan->len);
    char **targets = g_new0(char *, plan->len);
    unsigned prepared = 0, finished = 0;
    gboolean ok = TRUE;
    for (; ok && prepared < plan->len; ++prepared) {
        Rename *r = plan->pdata[prepared];
        char *name = g_filename_from_utf8(r->name, -1, NULL, NULL, NULL);
        char *parent = g_path_get_dirname(r->path);
        targets[prepared] = g_build_filename(parent, name, NULL);
        g_free(parent); g_free(name);
        if (!strcmp(targets[prepared], r->path)) continue;
        char *tmp = g_strdup_printf("%u", prepared);
        temporary[prepared] = g_build_filename(stage, tmp, NULL);
        g_free(tmp);
        if (g_cancellable_set_error_if_cancelled(job->cancel, error) ||
            !move_to(r->path, temporary[prepared], NULL, error)) {
            ok = FALSE;
            break;
        }
    }
    while (ok && finished < plan->len) {
        if (temporary[finished] && !move_to(temporary[finished], targets[finished], NULL, error)) ok = FALSE;
        else ++finished;
    }
    gboolean recovered = TRUE;
    if (!ok) {
        for (unsigned i = 0; i < finished; ++i)
            if (temporary[i] && !move_to(targets[i], temporary[i], NULL, NULL)) recovered = FALSE;
        for (unsigned i = 0; i < prepared; ++i)
            if (temporary[i] && !move_to(temporary[i], ((Rename *)plan->pdata[i])->path, NULL, NULL))
                recovered = FALSE;
        if (!recovered) {
            g_clear_error(error);
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Some original names could not be restored. Check %s.", stage);
        }
    }
    if (recovered) g_rmdir(stage);
    for (guint i = 0; i < plan->len; ++i) {
        g_free(temporary[i]); g_free(targets[i]);
    }
    g_free(temporary); g_free(targets); g_free(stage);
    return ok;
}

Job *job_new(Operation kind, const char *target, GPtrArray *paths, Conflict conflict)
{
    Job *job = g_new0(Job, 1);
    job->kind = kind;
    job->target = g_strdup(target);
    job->paths = paths ? paths : g_ptr_array_new_with_free_func(g_free);
    job->conflict = conflict;
    job->cancel = g_cancellable_new();
    g_mutex_init(&job->lock);
    return job;
}

void job_free(Job *job)
{
    g_clear_pointer(&job->paths, g_ptr_array_unref);
    g_clear_pointer(&job->trash_records, g_ptr_array_unref);
    g_clear_pointer(&job->rename, g_ptr_array_unref);
    g_clear_pointer(&job->purge, g_ptr_array_unref);
    g_clear_object(&job->cancel);
    g_free(job->target); g_free(job->origin); g_free(job->current); g_free(job->error);
    g_mutex_clear(&job->lock);
    g_free(job);
}

static gboolean process(Job *job, guint i, const char *path, GError **error)
{
    switch (job->kind) {
    case REMOVE: {
        GFile *file = g_file_new_for_path(path);
        gboolean ok = g_file_trash(file, job->cancel, error);
        g_object_unref(file);
        return ok;
    }
    case EXTRACT:
        return extract(job, path, error);
    case ZIP:
        return zip_selection(job, error);
    case PURGE:
        return purge(job, i, path, error);
    case RESTORE: {
        Rename *entry = job->trash_records->pdata[i];
        char *parent = g_path_get_dirname(entry->name);
        gboolean ok = (g_mkdir_with_parents(parent, 0777) == 0 || io_error(error, parent)) &&
                      install_entry(job, path, entry->name, TRUE, error);
        if (ok && g_unlink(entry->random) && errno != ENOENT) ok = io_error(error, entry->random);
        g_free(parent);
        return ok;
    }
    case COPY:
    case MOVE: {
        char *name = g_path_get_basename(path);
        char *target = g_build_filename(job->target, name, NULL);
        gboolean ok = install_entry(job, path, target, job->kind == MOVE, error);
        g_free(name); g_free(target);
        return ok;
    }
    case BULK_RENAME:
        return apply_plan(job, error);
    }
    return FALSE;
}

typedef struct {
    const char *path;
    ino_t ino;
    dev_t dev;
} Removed;

static void find_undo_records(Job *job, GArray *removed)
{
    if (!removed->len) return;
    job->trash_records = g_ptr_array_new_with_free_func(rename_free);
    GPtrArray *trash = model_trashed(NULL);
    GHashTable *sources = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < removed->len; ++i) {
        Removed *entry = &g_array_index(removed, Removed, i);
        g_hash_table_insert(sources, (gpointer)entry->path, entry);
    }
    for (guint i = 0; i < trash->len; ++i) {
        Entry *e = trash->pdata[i];
        Removed *origin = e->original ? g_hash_table_lookup(sources, e->original) : NULL;
        struct stat st;
        if (origin && e->trash_info && !g_lstat(e->path, &st) &&
            st.st_ino == origin->ino && st.st_dev == origin->dev) {
            Rename *record = rename_new(e->path, origin->path);
            record->random = g_strdup(e->trash_info);
            g_ptr_array_add(job->trash_records, record);
            g_hash_table_remove(sources, e->original);
        }
    }
    g_hash_table_unref(sources);
    g_ptr_array_unref(trash);
}

static void job_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    Job *job = data;
    gboolean batch = job->kind == BULK_RENAME || job->kind == ZIP;
    guint count = batch ? 1 : job->paths->len;
    GArray *removed = g_array_new(FALSE, FALSE, sizeof(Removed));
    for (guint i = 0; i < count && !g_cancellable_is_cancelled(cancel); ++i) {
        const char *path = batch ? "" : job->paths->pdata[i];
        if (job->kind != ZIP) job_current(job, path);
        GError *error = NULL;
        struct stat previous;
        gboolean was_here = job->kind == REMOVE && g_lstat(path, &previous) == 0;
        gboolean ok = process(job, i, path, &error);
        if (ok && was_here) {
            Removed origin = {path, previous.st_ino, previous.st_dev};
            g_array_append_val(removed, origin);
        }
        g_mutex_lock(&job->lock);
        if (ok) ++job->done;
        else {
            ++job->failed;
            if (!job->error) job->error = g_strdup(error ? error->message : "Operation failed.");
        }
        g_mutex_unlock(&job->lock);
        g_clear_error(&error);
    }
    find_undo_records(job, removed);
    g_array_unref(removed);
    g_task_return_boolean(task, (job->kind == ZIP && job->done) || !g_cancellable_is_cancelled(cancel));
}

static void job_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    App *app = data;
    Job *job = app->job;
    app->job = NULL;
    gboolean ok = g_task_propagate_boolean(G_TASK(result), NULL);
    if (!ok) model_notice(app, "Cancelled · %u completed", job->done);
    else if (job->failed) model_notice(app, "%u completed · %u skipped or failed · %s", job->done, job->failed, job->error);
    else {
        static const char *const labels[] = {"Copied", "Moved", "Moved to Trash", "Restored", "Extracted", "Renamed", "Permanently deleted"};
        if (job->kind == BULK_RENAME) model_notice(app, "%u items renamed", job->rename->len);
        else if (job->kind == ZIP) model_notice(app, "Created %s", job->current);
        else model_notice(app, "%s · %u %s", labels[job->kind], job->done, job->done == 1 ? "item" : "items");
    }
    if (job->done && (job->kind == REMOVE || job->kind == BULK_RENAME)) {
        g_ptr_array_add(app->undo, job);
        if (app->undo->len > 20) g_ptr_array_remove_index(app->undo, 0);
    } else job_free(job);
    if (app->close_after_job) app_quit(app, app->result);
    else model_refresh(app);
}

void job_start(App *app, Job *job)
{
    if (app->job) {
        model_notice(app, "An operation is already running.");
        job_free(job);
        return;
    }
    app->job = job;
    GTask *task = g_task_new(NULL, job->cancel, job_done, app);
    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, job, NULL);
    model_notice(app, NULL);
    g_task_run_in_thread(task, job_worker);
    g_object_unref(task);
}

void job_cancel(App *app)
{
    if (app->job) g_cancellable_cancel(app->job->cancel);
    app->dirty = TRUE;
}

enum { BULK_RANDOM_MAX = 24 };

static char *random_text(void)
{
    static const char chars[] = "abcdefghjkmnpqrstuvwxyz23456789";
    char *out = g_malloc(BULK_RANDOM_MAX + 1);
    for (int i = 0; i < BULK_RANDOM_MAX; ++i) out[i] = chars[g_random_int_range(0, sizeof chars - 1)];
    out[BULK_RANDOM_MAX] = 0;
    return out;
}

void bulk_start(App *app)
{
    GPtrArray *paths = model_selection(app);
    if (paths->len >= 2) {
        g_clear_pointer(&app->bulk, g_ptr_array_unref);
        app->bulk = g_ptr_array_new_with_free_func(rename_free);
        for (guint i = 0; i < paths->len; ++i) {
            char *name = g_filename_display_basename(paths->pdata[i]);
            g_ptr_array_add(app->bulk, rename_new(paths->pdata[i], name));
            g_free(name);
        }
        app->bulk_rules = (BulkRules){.start=1, .digits=2, .keep_name=TRUE, .keep_ext=TRUE, .before=TRUE};
        app->bulk_rule = BULK_NO_RULE;
        app->bulk_edit = -1;
        bulk_rebuild(app, FALSE);
    }
    g_ptr_array_unref(paths);
}

void bulk_set_rule(BulkRules *rules, BulkRule rule, const char *text)
{
    gint64 value = rule >= BULK_START ? g_ascii_strtoll(text, NULL, 10) : 0;
    switch (rule) {
    case BULK_PREFIX: g_strlcpy(rules->prefix, text, sizeof rules->prefix); break;
    case BULK_SUFFIX: g_strlcpy(rules->suffix, text, sizeof rules->suffix); break;
    case BULK_START: rules->start = CLAMP(value, 0, 99999999); break;
    case BULK_DIGITS: rules->digits = CLAMP(value, 0, 12); break;
    case BULK_RANDOM: rules->random = CLAMP(value, 0, BULK_RANDOM_MAX); break;
    default: break;
    }
}

void bulk_set_name(App *app, guint index, const char *name)
{
    Rename *row = app->bulk->pdata[index];
    g_free(row->custom);
    row->custom = g_strdup(name);
    g_free(row->name);
    row->name = g_strdup(name);
    bulk_validate(app);
    app->dirty = TRUE;
}

static char *bulk_name(const Rename *row, const BulkRules *rules, guint index)
{
    const char *ext = row->source_name + strlen(row->source_name);
    gsize len = strlen(row->source_name);
    if (rules->keep_ext) separate_name(row->source_name, &ext, &len);
    char counter[32] = "";
    if (rules->digits) g_snprintf(counter, sizeof counter, "%0*u", rules->digits, (unsigned)rules->start + index);
    g_autofree char *id = g_strdup_printf("%s%.*s", counter, rules->random, row->random ? row->random : "");
    if (!rules->keep_name) {
        const char *token = rules->before || rules->after ? id : "";
        if (!*rules->prefix && !*rules->suffix && !*token) return g_strdup("");
        return g_strconcat(rules->prefix, token, rules->suffix, ext, NULL);
    }
    gboolean before = rules->before && *id, after = rules->after && *id;
    return g_strdup_printf("%s%s%s%.*s%s%s%s%s", rules->prefix, before ? id : "", before ? "-" : "",
                           (int)len, row->source_name, after ? "-" : "", after ? id : "", rules->suffix, ext);
}

void bulk_rebuild(App *app, gboolean randomize)
{
    if (!app->bulk) return;
    BulkRules rules = app->bulk_rules;
    gboolean editing = app->field == BULK_EDIT;
    if (editing && app->bulk_rule != BULK_NO_RULE) bulk_set_rule(&rules, app->bulk_rule, app->edit);
    for (guint i = 0; i < app->bulk->len; ++i) {
        Rename *r = app->bulk->pdata[i];
        if (rules.random && (randomize || !r->random)) {
            g_free(r->random);
            r->random = random_text();
        }
        g_free(r->name);
        if (editing && app->bulk_edit == (int)i) r->name = g_strdup(app->edit);
        else r->name = r->custom ? g_strdup(r->custom) : bulk_name(r, &rules, i);
    }
    bulk_validate(app);
    app->dirty = TRUE;
}

gboolean bulk_validate(App *app)
{
    return app->bulk && app->bulk->len && rename_plan(app->bulk, TRUE);
}

void bulk_apply(App *app)
{
    if (!bulk_validate(app)) {
        model_notice(app, "Resolve the flagged names before renaming.");
        return;
    }
    if (app->field == BULK_EDIT) app_submit(app);
    Job *job = job_new(BULK_RENAME, NULL, NULL, SKIP);
    job->rename = g_steal_pointer(&app->bulk);
    job_start(app, job);
}
