/* xbox_dethrace.h -- what the Xbox layer's files share. */
#ifndef XBOX_DETHRACE_H
#define XBOX_DETHRACE_H

#include "brender.h"

/* xbox_main.c */
void xbx_log(const char* fmt, ...);
void xbx_fatal_screen(const char* message);
void xbx_log_stack(void);

/* xbox_os.c: the folder the game's DATA is in (default.xbe's, its game\ folder, or either on T:\), 0 when none has
 * one */
int xbx_game_dir(char* out, size_t size);

/* xbox_platform.c */
int xbx_video_init(void);
void xbx_video_use_gpu(void);
void xbx_video_clear(unsigned long colour);
void* xbx_video_device(void);
void xbx_video_size(int* w, int* h);
int xbx_video_hd_capable(void);

/* xbox_hd.c: the pack's 1280x720 mode (the game's hooks are in dethrace_xbox.h) */
void xbx_hd_draw_sides(void);

/* xbox_input.c: the pads as the keyboard (key_state: 256 bits, one a DOS scan code); calls handler on any change */
void xbx_input_init(void);
void xbx_input_poll(br_uint_32 key_state[8], void (*handler)(void));

/* the pads' own inputs, one bit each (xbx_pads_read): buttons, and each stick pushed one way */
enum {
    XBX_IN_A, XBX_IN_B, XBX_IN_X, XBX_IN_Y, XBX_IN_BLACK, XBX_IN_WHITE, XBX_IN_LT, XBX_IN_RT,
    XBX_IN_START, XBX_IN_BACK, XBX_IN_UP, XBX_IN_DOWN, XBX_IN_LEFT, XBX_IN_RIGHT, XBX_IN_LTHUMB, XBX_IN_RTHUMB,
    XBX_IN_LS_UP, XBX_IN_LS_DOWN, XBX_IN_LS_LEFT, XBX_IN_LS_RIGHT,
    XBX_IN_RS_UP, XBX_IN_RS_DOWN, XBX_IN_RS_LEFT, XBX_IN_RS_RIGHT,
    XBX_IN_COUNT
};
#define XBX_IN_BIT(i) (1u << (i))
unsigned xbx_pads_read(void); /* every pad together */
/* xbx_analog (dethrace_xbox.h): steer left / right and accelerate read analog when a stick / trigger is on them and
 * the Analog steering option is on; 0 = not past the dead zone */

/* xbox_controls.c: the driving actions and the pad inputs on each (saved on T:) */
int xbx_control_count(void);
const char* xbx_control_name(int action);
int xbx_control_keymap(int action); /* the game's key map entry (gKey_mapping index) */
unsigned xbx_control(int action);   /* XBX_IN_BIT's */
void xbx_control_set(int action, unsigned inputs);
void xbx_control_bind(int action, unsigned input, int add); /* an input on one action only */
void xbx_controls_reset(void);
void xbx_controls_load(void);
void xbx_controls_save(void);
const char* xbx_input_name(int input);
/* and the Options page's settings (saved with them) */
enum { XBX_OPT_WIDESCREEN, XBX_OPT_ANALOG, XBX_OPT_SIDE_ART, XBX_OPT_WINDOW_SHADING, XBX_OPT_TRILINEAR, XBX_OPT_SMOKE,
       XBX_OPT_RACE_ORDER, XBX_OPT_COUNT };
int xbx_option_count(void);
const char* xbx_option_name(int option);
int xbx_option(int option);
int xbx_option_values(int option);
const char* xbx_option_value_name(int option, int value);
void xbx_option_set(int option, int value);

/* xbox_menu.c: the port's own menu (Back) */
int xbx_menu_update(void); /* once a frame while open, and to see Back: nonzero while it holds the game */
void xbx_menu_draw(void);
void xbx_menu_swallow(void); /* the game gets no pad input until every button is up */
int xbx_menu_swallowing(unsigned now);

/* xbox_overlay.c: HD shapes and text over the picture, in a 960x720 layout of the 4:3 picture */
#define OVL_W 960
#define OVL_H 720
enum { OVL_FONT_BODY, OVL_FONT_TITLE, OVL_FONT_SMALL, OVL_FONT_COUNT };
enum { OVL_ALIGN_LEFT, OVL_ALIGN_CENTRE, OVL_ALIGN_RIGHT };
void ovl_begin(void* d3d_device, float pic_x, float pic_y, float pic_w, float pic_h, int disp_w, int disp_h);
void ovl_end(void);
void ovl_free(void);
void ovl_rect(float x0, float y0, float x1, float y1, unsigned top, unsigned bottom);
void ovl_round_rect(float x0, float y0, float x1, float y1, float radius, unsigned top, unsigned bottom);
void ovl_circle(float cx, float cy, float radius, unsigned colour);
void ovl_tri(float x0, float y0, float x1, float y1, float x2, float y2, unsigned colour);
void ovl_text(int font, float x, float y, const char* text, unsigned colour, int align);
float ovl_text_width(int font, const char* text);

/* xbox_audio.c */
void xbx_audio_pause(int paused);

/* xbox_osk.c: the on-screen keyboard while the game is typing (buttons: XBX_OSK_*, all pads together) */
#define XBX_OSK_UP 0x01
#define XBX_OSK_DOWN 0x02
#define XBX_OSK_LEFT 0x04
#define XBX_OSK_RIGHT 0x08
#define XBX_OSK_A 0x10
#define XBX_OSK_B 0x20
#define XBX_OSK_Y 0x40
#define XBX_OSK_START 0x80
#define XBX_OSK_BACK 0x100
void xbx_osk_input(int typing, unsigned buttons, br_uint_32 keys[8]);
void xbx_osk_draw(unsigned long* bits, int pitch_bytes, int w, int h);
int xbx_osk_active(void);

#endif
