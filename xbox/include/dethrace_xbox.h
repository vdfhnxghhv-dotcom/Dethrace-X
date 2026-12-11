/* dethrace_xbox.h -- included first in every Dethrace-X compile (after the RXDK's picolibc.h).
 *
 * The game reads its data with paths relative to the working directory ("DATA/RACES/CASTLE.TXT"); the RXDK's libc
 * keeps that at D:\, the folder default.xbe was started from (or its game\ folder when DATA is there), and takes
 * '/' as well as '\'. The disc can't be written
 * though, so the game's file calls go through xbx_* (xbox/src/xbox_files.c): what it writes (options, saved games,
 * key maps, DIAGNOST.TXT) goes to the title's T:\ drive, and a file there is read in place of the disc's copy. */
#ifndef DETHRACE_XBOX_H
#define DETHRACE_XBOX_H

#ifndef __ASSEMBLER__

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* picolibc makes these macros; BRender's lexer has struct members of the same names (s->getchar(s)) */
#undef getchar
#undef putchar

FILE* xbx_fopen(const char* path, const char* mode);
int xbx_access(const char* path, int mode);
int xbx_native_path(const char* path, char* out, size_t size);
int xbx_stat(const char* path, struct stat* st);
int xbx_remove(const char* path);
int xbx_rename(const char* from, const char* to);

#ifndef XBX_NO_REDIRECT
#define fopen(p, m) xbx_fopen(p, m)
#define access(p, m) xbx_access(p, m)
#define stat(p, b) xbx_stat(p, b)
#define remove(p) xbx_remove(p)
#define rename(a, b) xbx_rename(a, b)
#endif

/* the debug log (xbox/src/xbox_main.c): DbgPrint for xbWatson / XBDM, and T:\dethrace.log */
void xbx_log(const char* fmt, ...);
unsigned long xbx_memory_free(void); /* physical memory free now, bytes */
/* xboxd3d's direct 2D overlay (the page-table window): 1 only when dethrace.ini has Developers/DirectOverlay = 1 */
int xbx_direct_overlay(void);

/* data kept packed in memory (xbox/src/xbox_lz.c) */
unsigned long xbx_lz_bound(unsigned long n);
unsigned long xbx_lz_work_bytes(void);
unsigned long xbx_lz_pack(const void* src, unsigned long n, void* dst, void* work);
unsigned long xbx_lz_unpack(const void* src, unsigned long n, void* dst, unsigned long cap);

/* the SE / Meld pack's 1280x720 mode (xbox/src/xbox_hd.c): the game's hooks */
extern int gXbx_hd;
void xbx_hd_init(void);
void xbx_hd_screen_made(void);
void xbx_hd_adjust(void);
void xbx_hd_update(void);
void xbx_hd_race(int on);
void xbx_hd_menus(int on);
int xbx_hd_map_frame(void);
struct tCar_spec_struct;
void xbx_hd_car_hud(struct tCar_spec_struct* car);
const char* xbx_hd_pixelmap_alias(const char* name);
struct br_pixelmap;
struct br_pixelmap* xbx_hd_replay_begin(void); /* the Action Replay's controls: 640x480 to draw them on, or NULL */
void xbx_hd_replay_end(struct br_pixelmap* back); /* and that put on the back screen as the cockpit's picture is */

/* the pads (xbox/src/xbox_input.c): how far the analog inputs on a driving action (gKey_mapping index) are pushed,
 * 0..0x10000, or -1 for none; and how many of the game's interface screens (DoInterfaceScreen) are up, so the
 * pads are the menu keys in them even in a race (the in-race Options screens run with racing set) */
int xbx_analog(int keymap);

/* Options > Window shading (xbox/src/xbox_controls.c): car windows lit by the track's sun */
int xbx_window_shading(void);
/* Options > Texture filtering: blended between mipmap levels (trilinear), else the nearest level */
int xbx_trilinear(void);
/* Options > Smoke: as thick as the software renderer's middle, not the 3dfx version's thinner smoke */
int xbx_dense_smoke(void);
/* Options > Race order: the original game's (and Splat Pack's) races first, in their order */
int xbx_original_race_order(void);
void XbxApplyRaceOrder(void); /* the career's races put in the order the option has now (loading.c) */
extern int gXbx_interface_depth;

#endif
#endif
