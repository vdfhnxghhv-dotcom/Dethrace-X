/* xbox_os.c -- the harness's OS layer (harness/os.h) on the Xbox: files and folders through the RXDK's libc (its
 * working directory is D:\, where default.xbe is, or its game\ folder when the data is there), no console
 * (sockets: xbox_socket.c). */
#include "harness/os.h"
#include "harness/config.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <strings.h>

static DIR* directory_iterator;
static char name_buf[1024];

void OS_InstallSignalHandler(char* program_name) {
    (void)program_name;
}

void OS_RemoveSignalHandler(void) {
}

char* OS_GetNextFileInDirectory(void) {
    struct dirent* entry;

    if (directory_iterator == NULL) {
        return NULL;
    }
    while ((entry = readdir(directory_iterator)) != NULL) {
        if (entry->d_type == DT_REG) {
            return entry->d_name;
        }
    }
    closedir(directory_iterator);
    directory_iterator = NULL;
    return NULL;
}

char* OS_GetFirstFileInDirectory(char* path) {
    if (directory_iterator != NULL) {
        closedir(directory_iterator);
    }
    directory_iterator = opendir(path);
    if (directory_iterator == NULL) {
        return NULL;
    }
    return OS_GetNextFileInDirectory();
}

/* The Xbox's file systems ignore case, so a plain open does what the PC's case-insensitive search does. */
FILE* OS_fopen(const char* pathname, const char* mode) {
    FILE* f = fopen(pathname, mode);
    if (f == NULL && harness_game_config.verbose) {
        xbx_log("Failed to open \"%s\" (%s)\n", pathname, strerror(errno));
    }
    return f;
}

size_t OS_ConsoleReadPassword(char* pBuffer, size_t pBufferLen) {
    if (pBufferLen > 0) {
        pBuffer[0] = '\0';
    }
    return 0;
}

char* OS_Dirname(const char* path) {
    char* p;

    strncpy(name_buf, path, sizeof(name_buf) - 1);
    name_buf[sizeof(name_buf) - 1] = '\0';
    p = name_buf + strlen(name_buf);
    while (p > name_buf && p[-1] != '/' && p[-1] != '\\') {
        p--;
    }
    if (p == name_buf) {
        strcpy(name_buf, ".");
    } else {
        p[-1] = '\0';
        if (name_buf[0] == '\0' || (name_buf[1] == ':' && name_buf[2] == '\0')) {
            p[-1] = '\\';
            p[0] = '\0';
        }
    }
    return name_buf;
}

char* OS_Basename(const char* path) {
    const char* p = path + strlen(path);

    while (p > path && p[-1] != '/' && p[-1] != '\\') {
        p--;
    }
    strncpy(name_buf, p, sizeof(name_buf) - 1);
    name_buf[sizeof(name_buf) - 1] = '\0';
    return name_buf;
}

/* The folder the game's DATA sits in: default.xbe's own folder (D:\), or the game\ folder under it. 1 and the
 * folder in out when DATA/GENERAL.TXT is there, else 0. */
int xbx_game_dir(char* out, size_t size) {
    char cwd[512];
    static const char* kDirs[] = { "", "game", NULL };
    int i;

    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        strcpy(cwd, "D:\\");
    }
    for (i = 0; kDirs[i] != NULL; i++) {
        char dir[600];
        char probe[640];
        int n = snprintf(dir, sizeof(dir), "%s%s%s", cwd,
            (cwd[0] != '\0' && cwd[strlen(cwd) - 1] != '\\' && cwd[strlen(cwd) - 1] != '/') ? "\\" : "",
            kDirs[i]);

        if (n < 0 || n >= (int)sizeof(dir)) {
            continue;
        }
        n = snprintf(probe, sizeof(probe), "%s%sDATA/GENERAL.TXT", dir,
            (dir[0] != '\0' && dir[strlen(dir) - 1] != '\\' && dir[strlen(dir) - 1] != '/') ? "\\" : "");
        if (n > 0 && n < (int)sizeof(probe) && access(probe, F_OK) == 0) {
            if (out != NULL && size > 0) {
                strncpy(out, dir, size - 1);
                out[size - 1] = '\0';
            }
            return 1;
        }
    }
    return 0;
}

/* default.xbe's folder: the disc (or the folder on the hard disk it was started from), or the game\ folder under
 * it when that is where DATA is (the tree the build copies from). */
char* OS_GetWorkingDirectory(char* argv0) {
    (void)argv0;
    if (!xbx_game_dir(name_buf, sizeof(name_buf)) && getcwd(name_buf, sizeof(name_buf)) == NULL) {
        strcpy(name_buf, "D:\\");
    }
    return name_buf;
}

/* No per-user folder: dethrace.ini is read from beside default.xbe. */
int OS_GetPrefPath(char* dest, char* name) {
    (void)dest;
    (void)name;
    return -1;
}

/* the socket calls are in xbox_socket.c */
