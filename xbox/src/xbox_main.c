/* xbox_main.c -- Dethrace-X's entry point: what upstream's src/DETHRACE/main.c does (BRender's drivers, the harness,
 * the game), with the Xbox brought up first. Quitting the game goes back to the dashboard. */
#include "xbox_dethrace.h"

#include "harness/config.h"
#include "harness/hooks.h"

#include <stdarg.h>
#include <xtl.h>

extern int Harness_Init(int* argc, char* argv[]);
extern void Harness_Quit(void);
extern int original_main(int pArgc, char* pArgv[]);
extern int gGraf_spec_index;

static FILE* sLog;

void xbx_log(const char* fmt, ...) {
    char buf[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OutputDebugStringA(buf);
    if (sLog != NULL) {
        fputs(buf, sLog);
        fflush(sLog);
    }
}

/* xboxd3d's direct 2D overlay: opt-in through dethrace.ini (Developers/DirectOverlay = 1). */
int xbx_direct_overlay(void) {
    return harness_game_config.direct_overlay;
}

static void to_dashboard(void) {
    xbx_log("dethrace-x: back to the dashboard\n");
    XLaunchNewImage(NULL, NULL);
}

/* Something the game can't go on from: a red screen with the reason, until a button is pressed, then the dashboard. */
static void fatal_draw(const char* message, const char* detail) {
    void* device = xbx_video_device();
    char line[52];
    int w = 0, h = 0, n = 0, y;

    xbx_video_clear(0xFF600000);
    if (device == NULL) {
        return;
    }
    xbx_video_size(&w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    ovl_begin(device, 0.0f, 0.0f, (float)w, (float)h, w, h);
    ovl_text(OVL_FONT_TITLE, OVL_W * 0.5f, OVL_H * 0.5f - 96.0f, "Dethrace-X stopped", 0xFFFFFFFF,
        OVL_ALIGN_CENTRE);
    for (y = 0; message != NULL && *message != '\0' && y < 4; y++) {
        n = 0;
        while (message[n] != '\0' && message[n] != '\n' && n < (int)sizeof(line) - 1) {
            n++;
        }
        if (message[n] != '\0' && message[n] != '\n') {
            /* too long for one line: break at the last space */
            int cut = n;
            while (cut > 0 && message[cut] != ' ') {
                cut--;
            }
            n = cut > 0 ? cut : n;
        }
        memcpy(line, message, n);
        line[n] = '\0';
        message += n;
        while (*message == ' ' || *message == '\n') {
            message++;
        }
        ovl_text(OVL_FONT_BODY, OVL_W * 0.5f, OVL_H * 0.5f - 44.0f + y * 34.0f, line, 0xFFFFFFFF,
            OVL_ALIGN_CENTRE);
    }
    if (detail != NULL) {
        ovl_text(OVL_FONT_SMALL, OVL_W * 0.5f, OVL_H * 0.5f + 150.0f, detail, 0xFFC8C8C8, OVL_ALIGN_CENTRE);
    }
    ovl_end();
    IDirect3DDevice8_Present((IDirect3DDevice8*)device, NULL, NULL, NULL, NULL);
}

void xbx_fatal_screen(const char* message) {
    DWORD start;

    xbx_log("dethrace-x: FATAL: %s\n", message ? message : "");
    if (xbx_video_init() == 0) {
        fatal_draw(message, "The log is T:\\dethrace.log");
    }

    /* A thumbstick is not an option here, so don't wait forever: the screen is a report, not an input loop. After
       the timeout go back to the dashboard. (A title that never leaves this loop looks like a hung vCPU.) */
    start = GetTickCount();
    for (;;) {
        br_uint_32 keys[8];
        int i;
        int leave = (DWORD)(GetTickCount() - start) >= 20000;

        memset(keys, 0, sizeof(keys));
        Sleep(50);
        xbx_input_poll(keys, NULL);
        for (i = 0; i < 8; i++) {
            if (keys[i]) {
                leave = 1;
            }
        }
        if (leave) {
            break;
        }
    }

    xbx_log("dethrace-x: leaving the fatal screen\n");
    to_dashboard();
    /* XLaunchNewImage doesn't return when the dashboard starts. If it failed, retry without spinning the CPU. */
    for (;;) {
        XLaunchNewImage(NULL, NULL);
        Sleep(1000);
    }
}

/* the XBE's code sections, for telling code addresses on a stack apart from data */
#define MAX_RANGES 16
static DWORD sRangeLo[MAX_RANGES], sRangeHi[MAX_RANGES];
static int sRanges;

static void read_sections(void) {
    const BYTE* xbe = (const BYTE*)0x10000;
    DWORD n = *(const DWORD*)(xbe + 0x11C);
    const BYTE* sec = (const BYTE*)*(const DWORD*)(xbe + 0x120);
    DWORD i;
    for (i = 0; i < n && sRanges < MAX_RANGES; i++, sec += 0x38) {
        /* imagebld marks every section executable (.data and .rdata too), so go by name: .text, and the
           libraries' code sections (D3D, DSOUND, XPP, ...) but not their data ones (D3D_URW, DOLBY) */
        const char* name = (const char*)*(const DWORD*)(sec + 0x14);
        size_t len = strlen(name);
        int code = strcmp(name, ".text") == 0 ||
            (name[0] != '.' && strcmp(name, "DOLBY") != 0 && !(len > 4 && strcmp(name + len - 4, "_URW") == 0));
        if (code) {
            sRangeLo[sRanges] = *(const DWORD*)(sec + 4);
            sRangeHi[sRanges] = sRangeLo[sRanges] + *(const DWORD*)(sec + 8);
            sRanges++;
        }
    }
}

static int is_code(DWORD a) {
    int i;
    for (i = 0; i < sRanges; i++) {
        if (a >= sRangeLo[i] && a < sRangeHi[i]) {
            return 1;
        }
    }
    return 0;
}

/* For a fatal error, in the log: the code addresses on the calling thread's stack, newest first, and, for a stack
   dword pointing into the image at a code address (a function pointer in a struct), that pointer as
   "*<where>=<code>". The linker map (build/link/Dethrace-X.map) names them. */
void xbx_log_stack(void) {
    const BYTE* xbe = (const BYTE*)0x10000;
    DWORD image_end = 0x10000 + *(const DWORD*)(xbe + 0x10C);
    const DWORD* sp = (const DWORD*)_AddressOfReturnAddress();
    const DWORD* base = *(const DWORD* const*)((BYTE*)KeGetCurrentThread() + 0x1C);
    char line[256];
    int len = 0, found = 0, k;

    if (sRanges == 0) {
        read_sections();
    }
    for (k = 0; sp + k < base && found < 64; k++) {
        DWORD v = sp[k];
        if (is_code(v)) {
            len += snprintf(line + len, sizeof(line) - len, " %08lx", (unsigned long)v);
            found++;
        } else if (v >= 0x10000 && v + 4 <= image_end && (v & 3) == 0 && is_code(*(const DWORD*)v)) {
            len += snprintf(line + len, sizeof(line) - len, " *%08lx=%08lx", (unsigned long)v,
                (unsigned long)*(const DWORD*)v);
            found++;
        } else {
            continue;
        }
        if (len > 200) {
            xbx_log("stack:%s\n", line);
            len = 0;
        }
    }
    if (len > 0) {
        xbx_log("stack:%s\n", line);
    }
}

/* Replaces the libc one: its raise(SIGABRT) calls abort() again in RXDK-Libs, so an abort (BRender's
   "not implemented" rasterisers call it) ran the stack out instead of saying where it came from. */
void abort(void) {
    char msg[64];

    snprintf(msg, sizeof(msg), "abort() called from %p", __builtin_return_address(0));
    xbx_log_stack();
    xbx_fatal_screen(msg);
    for (;;) {
    }
}

void BR_CALLBACK _BrBeginHook(void) {
    struct br_device* BR_EXPORT BrDrv1SoftPrimBegin(char* arguments);
    struct br_device* BR_EXPORT BrDrv1SoftRendBegin(char* arguments);
    struct br_device* BR_EXPORT BrDrv1VirtualFramebufferBegin(char* arguments);
    struct br_device* BR_EXPORT BrDrv1XboxD3DBegin(char* arguments);

    BrDevAddStatic(NULL, BrDrv1SoftPrimBegin, NULL);
    BrDevAddStatic(NULL, BrDrv1SoftRendBegin, NULL);
    BrDevAddStatic(NULL, BrDrv1VirtualFramebufferBegin, NULL);
    BrDevAddStatic(NULL, BrDrv1XboxD3DBegin, NULL);
}

void BR_CALLBACK _BrEndHook(void) {
}

int main(int argc, char* argv[]) {
    static char* args[] = { "dethrace", NULL };
    int nargs = 1;
    int result;
    MEMORYSTATUS ms;
    char game_dir[512];
    char path[600];

    (void)argc;
    (void)argv;
    sLog = fopen("T:\\dethrace.log", "w");
    GlobalMemoryStatus(&ms);
    xbx_log("dethrace-x: start, %lu KB free of %lu KB\n", (unsigned long)(ms.dwAvailPhys / 1024),
        (unsigned long)(ms.dwTotalPhys / 1024));
    atexit(to_dashboard);

    xbx_input_init();

    /* the game's own files: DATA beside default.xbe, in the game\ folder with the tree that was built, or either on
       T:\ (the write drive, where a hard-disk copy can keep its files) */
    if (!xbx_game_dir(game_dir, sizeof(game_dir))) {
        xbx_fatal_screen("No game data: copy Carmageddon's DATA folder beside default.xbe, into game\\DATA, or onto "
                         "D:\\ or T:\\");
    }
    xbx_log("dethrace-x: game data in %s\n", game_dir);
    /* 640x480 when the data has it (the ini's Hires= can still say otherwise) */
    snprintf(path, sizeof(path), "%s/DATA/64X48X8/HEADUP.TXT", game_dir);
    if (access(path, F_OK) == 0) {
        gGraf_spec_index = 1;
    }

    /* always the GPU renderer (the game's 3dfx path on the xboxd3d driver), whatever the data: the 3dfx version's
     * smoke puff is made when the data has none (init.c InitSmokeStuff), and 320x200 data (the demos) is drawn by it
     * at 320x200. */
    harness_game_config.opengl_3dfx_mode = 1;
    xbx_video_use_gpu();
    if (xbx_video_init() != 0) {
        xbx_log("dethrace-x: no video\n");
    }

    result = Harness_Init(&nargs, args);
    if (result != 0) {
        xbx_fatal_screen("Harness_Init failed");
    }
    result = original_main(nargs, args);
    Harness_Quit();
    xbx_log("dethrace-x: game ended (%d)\n", result);
    to_dashboard();
    return result;
}
