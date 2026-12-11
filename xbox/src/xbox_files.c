/* xbox_files.c -- the game's file calls on the Xbox (see xbox/include/dethrace_xbox.h).
 *
 * Reads come from the disc (the working directory, D:\ or its game\ folder) unless the game has written that file
 * before: then from T:\ (the title's own place on the hard disk), where every write goes. Paths are kept as the game
 * gives them, relative to D:\ ("DATA/SAVEGAME/SAVE01.SAV" -> T:\DATA\SAVEGAME\SAVE01.SAV). */
/* XBX_NO_REDIRECT: given for all of xbox/src by tools/build.py (the header is force-included before this file) */
#include "dethrace_xbox.h"

#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>

#define OVERLAY_ROOT "T:\\"

/*
 * The path with its "." and ".." parts worked out, as Windows does before it opens a file: the Xbox's file system
 * takes them as names. Some cars of the 1280x720 pack reach a lo-res image that way (ROBIN.TXT's engine damage
 * "..\..\32X20X8\PIXELMAP\ENGDM.PIX", from the res folder's PIXELMAP). A ".." with nothing left to go up from is
 * dropped. Returns the path itself when there is nothing to work out or it doesn't fit.
 */
static const char* tidy_path(const char* path, char* out, size_t size) {
    const char* p = path;
    size_t start, n = 0;
    size_t seg[64];
    int depth = 0;
    char sep = '/';

    if (path == NULL || (strstr(path, "..") == NULL && strstr(path, "./") == NULL && strstr(path, ".\\") == NULL))
        return path;
    for (; *p; p++) {
        if (*p == '/' || *p == '\\') {
            sep = *p;
            break;
        }
    }
    p = path;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        out[n++] = *p++;
        out[n++] = *p++;
    }
    while (*p == '/' || *p == '\\') {
        out[n++] = sep;
        p++;
    }
    start = n;
    while (*p) {
        const char* e = p;
        size_t len;
        while (*e && *e != '/' && *e != '\\')
            e++;
        len = (size_t)(e - p);
        if (len == 2 && p[0] == '.' && p[1] == '.') {
            if (depth > 0)
                n = seg[--depth];
            else
                n = start;
        } else if (len != 0 && !(len == 1 && p[0] == '.')) {
            if (depth >= (int)(sizeof(seg) / sizeof(seg[0])) || n + len + 2 > size)
                return path;
            seg[depth++] = n;
            if (n > start)
                out[n++] = sep;
            memcpy(out + n, p, len);
            n += len;
        }
        p = *e ? e + 1 : e;
    }
    out[n] = '\0';
    return out;
}

/* The game's path as one under T:\, or 0 when it is somewhere else (another drive). */
static int overlay_path(const char* path, char* out, size_t size) {
    const char* p = path;
    size_t n;
    char* o;

    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        /* drive-absolute: only the disc's own files have a copy on T:\ */
        if (toupper((unsigned char)p[0]) != 'D') {
            return 0;
        }
        p += 2;
    }
    while (*p == '/' || *p == '\\') {
        p++;
    }
    while (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) {
        p += 2;
    }
    n = strlen(OVERLAY_ROOT) + strlen(p) + 1;
    if (n > size) {
        return 0;
    }
    strcpy(out, OVERLAY_ROOT);
    o = out + strlen(OVERLAY_ROOT);
    for (; *p; p++) {
        *o++ = *p == '/' ? '\\' : *p;
    }
    *o = '\0';
    return 1;
}

/* Makes the folders a file under T:\ goes in. */
static void make_parents(const char* path) {
    char tmp[512];
    char* p;

    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    for (p = tmp + strlen(OVERLAY_ROOT); *p; p++) {
        if (*p == '\\') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '\\';
        }
    }
}

static int is_write_mode(const char* mode) {
    return strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL || strchr(mode, '+') != NULL;
}

static int file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

/* Copies a disc file to its place under T:\ (for "a" and "r+" opens of files not written yet). */
static void copy_to_overlay(const char* from, const char* to) {
    FILE* in;
    FILE* out;
    char buf[4096];
    size_t n;

    in = fopen(from, "rb");
    if (in == NULL) {
        return;
    }
    make_parents(to);
    out = fopen(to, "wb");
    if (out != NULL) {
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
            fwrite(buf, 1, n, out);
        }
        fclose(out);
    }
    fclose(in);
}

static FILE* open_file(const char* path, const char* mode) {
    char ov[512];

    if (!overlay_path(path, ov, sizeof(ov))) {
        return fopen(path, mode);
    }
    if (is_write_mode(mode)) {
        if (strchr(mode, 'w') == NULL && !file_exists(ov)) {
            copy_to_overlay(path, ov);
        }
        make_parents(ov);
        return fopen(ov, mode);
    }
    if (file_exists(ov)) {
        return fopen(ov, mode);
    }
    return fopen(path, mode);
}

FILE* xbx_fopen(const char* path, const char* mode) {
    char tp[512];
    FILE* f = open_file(tidy_path(path, tp, sizeof(tp)), mode);
    return f;
}

/* The file a read-only xbx_fopen of the game's path would open, as a full path with backslashes for the Win32
 * file calls (the sound streamer reads with ReadFile). 0 when it doesn't fit. */
int xbx_native_path(const char* path, char* out, size_t size) {
    char ov[512];
    char tp[512];
    const char* p;
    char* o;
    char* end = out + size - 1;
    int sep = 0;

    path = tidy_path(path, tp, sizeof(tp));
    p = path;
    if (overlay_path(path, ov, sizeof(ov)) && file_exists(ov)) {
        p = ov;
    }
    o = out;
    if (!(isalpha((unsigned char)p[0]) && p[1] == ':')) {
        char cwd[512];
        const char* c;

        /* a relative path is under the working directory, which is D:\ or its game\ folder (OS_GetWorkingDirectory) */
        if (getcwd(cwd, sizeof(cwd)) == NULL) {
            strcpy(cwd, "D:\\");
        }
        for (c = cwd; *c != '\0'; c++) {
            if (o >= end) {
                return 0;
            }
            *o++ = *c == '/' ? '\\' : *c;
            sep = *c == '\\' || *c == '/';
        }
        if (!sep) {
            if (o >= end) {
                return 0;
            }
            *o++ = '\\';
            sep = 1;
        }
    }
    for (; *p; p++) {
        int is_sep = *p == '/' || *p == '\\';
        if (is_sep && sep) {
            continue; /* "D:\/DATA" -> "D:\DATA" */
        }
        if (o >= end) {
            return 0;
        }
        *o++ = is_sep ? '\\' : *p;
        sep = is_sep;
    }
    *o = '\0';
    return 1;
}

int xbx_access(const char* path, int mode) {
    char ov[512];
    char tp[512];

    path = tidy_path(path, tp, sizeof(tp));
    if (overlay_path(path, ov, sizeof(ov)) && access(ov, mode) == 0) {
        return 0;
    }
    if (mode & W_OK) {
        /* everything the game may write is writable: it goes to T:\ */
        return access(path, F_OK);
    }
    return access(path, mode);
}

int xbx_stat(const char* path, struct stat* st) {
    char ov[512];
    char tp[512];
    int r;

    path = tidy_path(path, tp, sizeof(tp));
    if (overlay_path(path, ov, sizeof(ov)) && stat(ov, st) == 0) {
        r = 0;
    } else {
        r = stat(path, st);
    }
    return r;
}

int xbx_remove(const char* path) {
    char ov[512];
    char tp[512];

    path = tidy_path(path, tp, sizeof(tp));
    if (overlay_path(path, ov, sizeof(ov))) {
        return remove(ov);
    }
    return remove(path);
}

int xbx_rename(const char* from, const char* to) {
    char ov_from[512];
    char ov_to[512];
    char tf[512];
    char tt[512];

    from = tidy_path(from, tf, sizeof(tf));
    to = tidy_path(to, tt, sizeof(tt));
    if (overlay_path(from, ov_from, sizeof(ov_from)) && overlay_path(to, ov_to, sizeof(ov_to))) {
        if (!file_exists(ov_from)) {
            copy_to_overlay(from, ov_from);
        }
        make_parents(ov_to);
        return rename(ov_from, ov_to);
    }
    return rename(from, to);
}
