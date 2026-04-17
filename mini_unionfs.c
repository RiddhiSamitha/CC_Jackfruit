#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <libgen.h>

/* ─────────────────────────────────────────────
   Global State
   ───────────────────────────────────────────── */
struct mini_unionfs_state {
    char *lower_dir;
    char *upper_dir;
};

#define STATE ((struct mini_unionfs_state *) fuse_get_context()->private_data)

/* ─────────────────────────────────────────────
   Helper: build full path in a layer
   ───────────────────────────────────────────── */
static void make_path(char *out, const char *base, const char *rel) {
    snprintf(out, PATH_MAX, "%s%s", base, rel);
}

/* ─────────────────────────────────────────────
   Helper: build whiteout path  (.wh.<filename>)
   ───────────────────────────────────────────── */
static void make_whiteout_path(char *out, const char *upper, const char *rel) {
    /* Split into dir + basename */
    char tmp[PATH_MAX];
    snprintf(tmp, PATH_MAX, "%s", rel);

    char *dir_part  = dirname(tmp);

    char tmp2[PATH_MAX];
    snprintf(tmp2, PATH_MAX, "%s", rel);
    char *base_part = basename(tmp2);

    if (strcmp(dir_part, "/") == 0 || strcmp(dir_part, ".") == 0)
        snprintf(out, PATH_MAX, "%s/.wh.%s", upper, base_part);
    else
        snprintf(out, PATH_MAX, "%s%s/.wh.%s", upper, dir_part, base_part);
}

/* ─────────────────────────────────────────────
   Helper: check if whiteout exists for path
   ───────────────────────────────────────────── */
static int is_whiteout(const char *path) {
    char wh[PATH_MAX];
    make_whiteout_path(wh, STATE->upper_dir, path);
    struct stat st;
    return (lstat(wh, &st) == 0);
}

/* ─────────────────────────────────────────────
   Helper: resolve where a file actually lives
   Returns: 0 = upper, 1 = lower, -ENOENT = not found / whited out
   Also fills resolved_path with the real FS path.
   ───────────────────────────────────────────── */
static int resolve_path(const char *path, char *resolved_path) {
    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);
    make_path(lower_path, STATE->lower_dir, path);

    /* 1. Whiteout check */
    if (is_whiteout(path))
        return -ENOENT;

    /* 2. Upper layer? */
    struct stat st;
    if (lstat(upper_path, &st) == 0) {
        if (resolved_path) strncpy(resolved_path, upper_path, PATH_MAX);
        return 0;
    }

    /* 3. Lower layer? */
    if (lstat(lower_path, &st) == 0) {
        if (resolved_path) strncpy(resolved_path, lower_path, PATH_MAX);
        return 1;
    }

    return -ENOENT;
}

/* ─────────────────────────────────────────────
   Helper: Copy-on-Write  (lower -> upper)
   ───────────────────────────────────────────── */
static int cow_copy(const char *path) {
    char lower_path[PATH_MAX], upper_path[PATH_MAX];
    make_path(lower_path, STATE->lower_dir, path);
    make_path(upper_path, STATE->upper_dir, path);

    /* Make sure parent dir exists in upper */
    char tmp[PATH_MAX];
    strncpy(tmp, upper_path, PATH_MAX);
    char *dir = dirname(tmp);
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dir);
    system(cmd);

    /* Copy file */
    int src = open(lower_path, O_RDONLY);
    if (src < 0) return -errno;

    struct stat st;
    fstat(src, &st);

    int dst = open(upper_path, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (dst < 0) { close(src); return -errno; }

    char buf[65536];
    ssize_t n;
    while ((n = read(src, buf, sizeof(buf))) > 0)
        write(dst, buf, n);

    close(src);
    close(dst);
    return 0;
}

/* ═══════════════════════════════════════════
   FUSE OPERATIONS
   ═══════════════════════════════════════════ */

/* getattr — stat() equivalent */
static int unionfs_getattr(const char *path, struct stat *stbuf,
                            struct fuse_file_info *fi) {
    (void) fi;
    char resolved[PATH_MAX];
    int layer = resolve_path(path, resolved);
    if (layer < 0) return layer;
    if (lstat(resolved, stbuf) < 0) return -errno;
    return 0;
}

/* readdir — list directory */
static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                            off_t offset, struct fuse_file_info *fi,
                            enum fuse_readdir_flags flags) {
    (void) offset; (void) fi; (void) flags;

    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);
    make_path(lower_path, STATE->lower_dir, path);

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    /* Track seen names to avoid duplicates */
    char seen[1024][256];
    int  seen_count = 0;

    auto int already_seen(const char *name) {
        for (int i = 0; i < seen_count; i++)
            if (strcmp(seen[i], name) == 0) return 1;
        return 0;
    }

    /* Read upper dir */
    DIR *d = opendir(upper_path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            /* Skip whiteout marker files themselves */
            if (strncmp(de->d_name, ".wh.", 4) == 0)
                continue;
            if (!already_seen(de->d_name)) {
                strncpy(seen[seen_count++], de->d_name, 255);
                filler(buf, de->d_name, NULL, 0, 0);
            }
        }
        closedir(d);
    }

    /* Read lower dir — skip whited-out entries */
    d = opendir(lower_path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;

            /* Build virtual path for whiteout check */
            char vpath[PATH_MAX];
            if (strcmp(path, "/") == 0)
                snprintf(vpath, PATH_MAX, "/%s", de->d_name);
            else
                snprintf(vpath, PATH_MAX, "%s/%s", path, de->d_name);

            if (is_whiteout(vpath))    continue;
            if (already_seen(de->d_name)) continue;

            strncpy(seen[seen_count++], de->d_name, 255);
            filler(buf, de->d_name, NULL, 0, 0);
        }
        closedir(d);
    }

    return 0;
}

/* open — trigger CoW if writing to lower file */
static int unionfs_open(const char *path, struct fuse_file_info *fi) {
    char resolved[PATH_MAX];
    int layer = resolve_path(path, resolved);
    if (layer < 0) return layer;

    /* Writing to a lower-layer file → CoW */
    if (layer == 1 && (fi->flags & O_ACCMODE) != O_RDONLY) {
        int rc = cow_copy(path);
        if (rc < 0) return rc;
    }
    return 0;
}

/* read */
static int unionfs_read(const char *path, char *buf, size_t size, off_t offset,
                         struct fuse_file_info *fi) {
    (void) fi;
    char resolved[PATH_MAX];
    int layer = resolve_path(path, resolved);
    if (layer < 0) return layer;

    int fd = open(resolved, O_RDONLY);
    if (fd < 0) return -errno;

    ssize_t res = pread(fd, buf, size, offset);
    close(fd);
    if (res < 0) return -errno;
    return (int)res;
}

/* write — always writes to upper (CoW already triggered in open) */
static int unionfs_write(const char *path, const char *buf, size_t size,
                          off_t offset, struct fuse_file_info *fi) {
    (void) fi;
    char upper_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);

    int fd = open(upper_path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return -errno;

    ssize_t res = pwrite(fd, buf, size, offset);
    close(fd);
    if (res < 0) return -errno;
    return (int)res;
}

/* create — new files always go into upper */
static int unionfs_create(const char *path, mode_t mode,
                           struct fuse_file_info *fi) {
    (void) fi;
    char upper_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);

    /* Ensure parent exists */
    char tmp[PATH_MAX];
    strncpy(tmp, upper_path, PATH_MAX);
    char *dir = dirname(tmp);
    char cmd[PATH_MAX * 2];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dir);
    system(cmd);

    int fd = open(upper_path, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd < 0) return -errno;
    close(fd);
    return 0;
}

/* unlink — physical delete from upper, or whiteout for lower */
static int unionfs_unlink(const char *path) {
    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);
    make_path(lower_path, STATE->lower_dir, path);

    struct stat st;

    if (lstat(upper_path, &st) == 0) {
        /* File is in upper — just delete it */
        if (unlink(upper_path) < 0) return -errno;
        /* If also in lower, still need whiteout */
        if (lstat(lower_path, &st) == 0) {
            char wh[PATH_MAX];
            make_whiteout_path(wh, STATE->upper_dir, path);
            int fd = open(wh, O_CREAT | O_WRONLY, 0000);
            if (fd >= 0) close(fd);
        }
        return 0;
    }

    if (lstat(lower_path, &st) == 0) {
        /* File only in lower — create whiteout */
        char wh[PATH_MAX];
        make_whiteout_path(wh, STATE->upper_dir, path);
        int fd = open(wh, O_CREAT | O_WRONLY, 0000);
        if (fd < 0) return -errno;
        close(fd);
        return 0;
    }

    return -ENOENT;
}

/* mkdir */
static int unionfs_mkdir(const char *path, mode_t mode) {
    char upper_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);
    if (mkdir(upper_path, mode) < 0) return -errno;
    return 0;
}

/* rmdir */
static int unionfs_rmdir(const char *path) {
    char upper_path[PATH_MAX];
    make_path(upper_path, STATE->upper_dir, path);
    if (rmdir(upper_path) < 0) return -errno;
    return 0;
}

/* truncate — needed so editors can overwrite files */
static int unionfs_truncate(const char *path, off_t size,
                              struct fuse_file_info *fi) {
    (void) fi;
    char resolved[PATH_MAX];
    int layer = resolve_path(path, resolved);
    if (layer < 0) return layer;

    /* If in lower, CoW first */
    if (layer == 1) {
        int rc = cow_copy(path);
        if (rc < 0) return rc;
        char upper_path[PATH_MAX];
        make_path(upper_path, STATE->upper_dir, path);
        strncpy(resolved, upper_path, PATH_MAX);
    }

    if (truncate(resolved, size) < 0) return -errno;
    return 0;
}

/* ─────────────────────────────────────────────
   Operation table
   ───────────────────────────────────────────── */
static struct fuse_operations unionfs_oper = {
    .getattr  = unionfs_getattr,
    .readdir  = unionfs_readdir,
    .open     = unionfs_open,
    .read     = unionfs_read,
    .write    = unionfs_write,
    .create   = unionfs_create,
    .unlink   = unionfs_unlink,
    .mkdir    = unionfs_mkdir,
    .rmdir    = unionfs_rmdir,
    .truncate = unionfs_truncate,
};

/* ─────────────────────────────────────────────
   main
   ───────────────────────────────────────────── */
int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr,
            "Usage: %s <lower_dir> <upper_dir> <mount_point> [fuse options]\n",
            argv[0]);
        return 1;
    }

    struct mini_unionfs_state *state = calloc(1, sizeof(*state));
    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    if (!state->lower_dir || !state->upper_dir) {
        fprintf(stderr, "Error: lower_dir or upper_dir does not exist.\n");
        return 1;
    }

    /* Shift args: remove lower_dir and upper_dir, keep mount_point */
    argv[1] = argv[3];
    argc   -= 2;

    printf("Mini-UnionFS starting...\n");
    printf("  Lower (read-only): %s\n", state->lower_dir);
    printf("  Upper (read-write): %s\n", state->upper_dir);
    printf("  Mount point: %s\n", argv[1]);

    return fuse_main(argc, argv, &unionfs_oper, state);
}
