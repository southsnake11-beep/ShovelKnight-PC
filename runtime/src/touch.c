/* The on-screen gamepad (Android; SK_TOUCH=1 on the PC, with the mouse as a finger).
 *
 * What it does: an SDL3 virtual gamepad is attached at SDL_Init, so the game finds a controller like any other (its
 * own bindings apply: A jump, X attack, Y relic, L/R, Start, Back for the items). Fingers (SDL3 finger events, every
 * touch device) press its buttons: a finger that lands on a button holds it until it lifts; a finger on the d-pad
 * presses one of 8 directions from its angle (a diagonal presses two) and follows the finger. Every frame, before the
 * swap, the controls are drawn over the game with their own GLES program, and the game's GL state is put back.
 * The look is the agreed mock-up (docs/mockups/touchpad.html): round white pixel-art buttons drawn on 32x32 grids
 * (a 2-pixel ring + a Lucide icon, tools/touch_icons.py) and scaled with nearest filtering; the d-pad is one ring with
 * the same arrow turned to its four sides.
 * The pad shows everywhere, menus and cut-scenes included (the user's choice: the safest). With SK_TOUCH_MENUS=1
 * the screen decides instead (screen_mode): the pad in play, a skip button in cut-scenes,
 * nothing in menus: a tap walks the game's cursor to the touched item and confirms it (menu_touch.c), a swipe moves
 * it one step, two fingers go back (B).
 * What it does not do: touch on each menu's items, layout editing.
 */
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengles2.h>
#include <math.h>
#include <string.h>

#include "hle.h"
#include "touch_icons.h"

extern SDL_Window *sk_window;

enum { B_JUMP, B_ATTACK, B_RELIC, B_PREV, B_NEXT, B_ITEMS, B_PAUSE, B_SKIP, B_EYE, NB };
static const struct {
    const uint16_t *icon;
    int pad_button;                       /* SDL_GamepadButton; -1: ours (the eye) */
    float size, x, y;                     /* mock-up units (a 540-high screen); x < 0 from the right, y < 0 from the bottom */
} BTN[NB] = {
    [B_JUMP] = {ICON_JUMP, SDL_GAMEPAD_BUTTON_SOUTH, 104, -30, -30},
    [B_ATTACK] = {ICON_ATTACK, SDL_GAMEPAD_BUTTON_WEST, 92, -150, -24},
    [B_RELIC] = {ICON_RELIC, SDL_GAMEPAD_BUTTON_NORTH, 72, -138, -142},
    [B_PREV] = {ICON_PREV, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 64, 28, 18},
    [B_NEXT] = {ICON_NEXT, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 64, -28, 18},
    [B_ITEMS] = {ICON_ITEMS, SDL_GAMEPAD_BUTTON_BACK, 56, 112, 22},
    [B_PAUSE] = {ICON_PAUSE, SDL_GAMEPAD_BUTTON_START, 56, -112, 22},
    [B_SKIP] = {ICON_SKIP, SDL_GAMEPAD_BUTTON_START, 96, -34, -34},
    [B_EYE] = {ICON_EYE, -1, 56, -184, 22},                   /* shows / hides the rest; beside the pause */
};

/* What the screen is, from the game's own state machine: the current state is [0xD34070 + 0xC] (read by the game's
 * getter at 0x4EC930), an index into its table of states at 0xCB0988 (28 bytes each: enum name, name, ..., category
 * at +0x10, kind at +0x14). Category "Cinematics": a cut-scene, only the skip button. Kind 3 (menus, utilities):
 * no pad, the screen is touched (gestures for now). Anything else is played: the whole pad. */
enum { MODE_PLAY, MODE_MENU, MODE_CINEMA };
static int screen_mode(void) {
    if (!getenv("SK_TOUCH_MENUS")) return MODE_PLAY;           /* the pad everywhere (the user's choice): menus by pad */
    uint32_t i = R32(0x00D3407Cu);
    if (i >= 0x1C5u) return MODE_PLAY;
    uint32_t e = 0x00CB0988u + 28u * i, cat = R32(e + 0x10), kind = R32(e + 0x14);
    if (cat && !strcmp(STR(cat), "Cinematics")) return MODE_CINEMA;
    if (kind == 3 || kind == 2 || kind == 5) return MODE_MENU;
    return MODE_PLAY;
}
static int mode = -1;
static int visible(int b) {
    if (b == B_EYE) return mode == MODE_PLAY || mode == MODE_CINEMA;
    if (mode == MODE_CINEMA) return b == B_SKIP;
    if (mode == MODE_PLAY) return b != B_SKIP;
    return 0;
}
#define DPAD_SIZE 150.0f
#define DPAD_X 34.0f
#define DPAD_Y (-30.0f)
static const int DIR_BTN[4] = {SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
                               SDL_GAMEPAD_BUTTON_DPAD_LEFT};

static int enabled;
/* The eye button (beside the pause) hides and shows the rest of the pad. A real controller (USB / Bluetooth) plugged
 * in hides it too, and unplugging the last one shows it again. vjoy_id is our own virtual pad, which does not count. */
static SDL_JoystickID vjoy_id;
static int real_pads, controls_hidden;
static int count_real_pads(void) {                             /* gamepads only: some phones list sensors as joysticks */
    int n = 0, real = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) if (ids[i] != vjoy_id) real++;
    SDL_free(ids);
    return real;
}
static void pads_changed(int n) {
    if (n > real_pads) controls_hidden = 1;                    /* a controller plugged in */
    else if (n == 0 && real_pads > 0) controls_hidden = 0;     /* the last one unplugged */
    if (n != real_pads) usf_log("touch: %d real controller(s)\n", n);
    real_pads = n;
}
static SDL_Joystick *vjoy;
static float alpha = 0.85f, scale = 1.0f;

/* fingers: which control each one holds (-1 none, NB = the d-pad) */
#define MAXF 10
static struct { SDL_FingerID id; int used, ctl; } fingers[MAXF];
static int pressed[NB], dirs[4];

/* ---- layout (window pixels) ---- */
static int win_w, win_h;
static void rect_of(float size, float x, float y, float *cx, float *cy, float *r) {
    float u = (float)win_h / 540.0f, s = size * u * scale;
    float left = x >= 0 ? x * u : (float)win_w + x * u - s, top = y >= 0 ? y * u : (float)win_h + y * u - s;
    *cx = left + s / 2;
    *cy = top + s / 2;
    *r = s / 2;
}

/* ---- input ---- */
static void set_button(int b, int down) {
    if (!vjoy || b < 0) return;
    bool ok = SDL_SetJoystickVirtualButton(vjoy, b, down);
    if (getenv("SK_LOG_EVENTS")) {
        SDL_UpdateJoysticks();
        fprintf(stderr, "usf: vbutton %d=%d ok %d -> reads %d (%s)\n", b, down, ok, SDL_GetJoystickButton(vjoy, b), ok ? "" : SDL_GetError());
    }
}
static void apply_dirs(const int d[4]) {
    for (int k = 0; k < 4; k++)
        if (d[k] != dirs[k]) { dirs[k] = d[k]; set_button(DIR_BTN[k], d[k]); }
}
static void dpad_from(float x, float y) {
    float cx, cy, r;
    rect_of(DPAD_SIZE, DPAD_X, DPAD_Y, &cx, &cy, &r);
    float dx = x - cx, dy = y - cy;
    int d[4] = {0};
    if (hypotf(dx, dy) > r * 0.12f) {
        int s = (int)lroundf(atan2f(dy, dx) / (float)(M_PI / 4));          /* -4..4: 0 right, 2 down, -2 up */
        static const int m[9][4] = {{0, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 0, 0}, {1, 1, 0, 0}, {0, 1, 0, 0},
                                    {0, 1, 1, 0}, {0, 0, 1, 0}, {0, 0, 1, 1}, {0, 0, 0, 1}};
        memcpy(d, m[s + 4], sizeof d);
    }
    apply_dirs(d);
}
static int hit(float x, float y) {
    float cx, cy, r;
    rect_of(DPAD_SIZE, DPAD_X, DPAD_Y, &cx, &cy, &r);
    if (mode == MODE_PLAY && hypotf(x - cx, y - cy) <= r * 1.25f) return NB;
    int best = -1;
    float bd = 1e9f;
    for (int b = 0; b < NB; b++) {
        if (!visible(b)) continue;
        rect_of(BTN[b].size, BTN[b].x, BTN[b].y, &cx, &cy, &r);
        float d = hypotf(x - cx, y - cy);
        if (d <= r * 1.2f && d / r < bd) { bd = d / r; best = b; }
    }
    return best;
}

/* Menus (until each menu's items are known): a tap confirms (A), a swipe moves the cursor one step (d-pad), a
 * two-finger tap goes back (B). A press is held a few frames so the game sees it (touch_draw counts them down). */
static int pulse_button = -1, pulse_frames;
static void pulse(int button) {
    if (pulse_button >= 0) set_button(pulse_button, 0);
    pulse_button = button;
    pulse_frames = 4;
    set_button(button, 1);
}
void touch_pulse(int button);
void touch_pulse(int button) { pulse(button); }                /* menu_touch.c */
void touch_set_button(int button, int down);
void touch_set_button(int button, int down) { set_button(button, down); }   /* devtools.c: scripted pad (tests) */
void menu_touch_tap(float x, float y);
int menu_touch_busy(void);
void menu_touch_frame(int w, int h);
static struct { float x, y; int n, down; } gesture;
static void menu_gesture(const SDL_Event *e, float x, float y) {
    if (e->type == SDL_EVENT_FINGER_DOWN) {
        if (!gesture.down) { gesture.x = x; gesture.y = y; gesture.n = 0; }
        gesture.down++;
        if (gesture.down > gesture.n) gesture.n = gesture.down;
        return;
    }
    if (e->type == SDL_EVENT_FINGER_MOTION) return;
    if (--gesture.down > 0) return;                             /* the last finger lifted: decide */
    gesture.down = 0;
    float dx = x - gesture.x, dy = y - gesture.y, d = (float)win_h * 0.06f;
    if (gesture.n >= 2) pulse(SDL_GAMEPAD_BUTTON_EAST);
    else if (fabsf(dx) < d && fabsf(dy) < d) { if (!menu_touch_busy()) menu_touch_tap(x, y); }   /* walk the cursor there */
    else if (fabsf(dy) >= fabsf(dx)) pulse(dy < 0 ? SDL_GAMEPAD_BUTTON_DPAD_UP : SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    else pulse(dx < 0 ? SDL_GAMEPAD_BUTTON_DPAD_LEFT : SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
}

/* SDL3 finger events (normalised to the window); returns 1 when the event was a touch */
int touch_event(const SDL_Event *e);
int touch_event(const SDL_Event *e) {
    if (!enabled) return 0;
    if (e->type == SDL_EVENT_JOYSTICK_ADDED || e->type == SDL_EVENT_JOYSTICK_REMOVED) {
        pads_changed(count_real_pads());
        return 0;                                               /* the game's bridge sees it too */
    }
    if (e->type != SDL_EVENT_FINGER_DOWN && e->type != SDL_EVENT_FINGER_MOTION && e->type != SDL_EVENT_FINGER_UP &&
        e->type != SDL_EVENT_FINGER_CANCELED)
        return 0;
    float x = e->tfinger.x * (float)win_w, y = e->tfinger.y * (float)win_h;
    if (mode == MODE_MENU) { menu_gesture(e, x, y); return 1; }
    int i = 0;
    while (i < MAXF && !(fingers[i].used && fingers[i].id == e->tfinger.fingerID)) i++;
    if (e->type == SDL_EVENT_FINGER_DOWN) {
        if (i < MAXF) return 1;
        for (i = 0; i < MAXF && fingers[i].used; i++) {}
        if (i == MAXF) return 1;
        int c = hit(x, y);
        if (c == B_EYE) { controls_hidden = !controls_hidden; return 1; }   /* the eye: hide / show the rest */
        if (controls_hidden) return 1;                         /* hidden: only the eye answers */
        fingers[i].used = 1;
        fingers[i].id = e->tfinger.fingerID;
        fingers[i].ctl = c;
        if (c == NB) dpad_from(x, y);
        else if (c >= 0 && !pressed[c]++) set_button(BTN[c].pad_button, 1);
        return 1;
    }
    if (i == MAXF) return 1;
    if (e->type == SDL_EVENT_FINGER_MOTION) {
        if (fingers[i].ctl == NB) dpad_from(x, y);
        return 1;
    }
    int c = fingers[i].ctl;                                    /* up / cancelled */
    fingers[i].used = 0;
    if (c == NB) { int z[4] = {0}; apply_dirs(z); }
    else if (c >= 0 && pressed[c] && !--pressed[c]) set_button(BTN[c].pad_button, 0);
    return 1;
}

/* ---- the controller ---- */
void touch_init(void);
void touch_init(void) {
#ifdef __ANDROID__
    enabled = !getenv("SK_NO_TOUCH");
#else
    enabled = getenv("SK_TOUCH") != NULL;
#endif
    if (!enabled) return;
    if (getenv("SK_TOUCH_ALPHA")) alpha = (float)atof(getenv("SK_TOUCH_ALPHA"));
    if (getenv("SK_TOUCH_SIZE")) scale = (float)atof(getenv("SK_TOUCH_SIZE"));
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");             /* a finger is not also a mouse click */
#ifndef __ANDROID__
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "1");             /* PC test: the mouse is a finger */
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");   /* the virtual pad counts even unfocused (tests) */
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    d.name = "Touch controls";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    vjoy_id = id;
    if (getenv("SK_FAKE_PAD")) {                                /* test: a second virtual gamepad stands for a real one */
        SDL_VirtualJoystickDesc f = d;
        f.name = "Test controller";
        SDL_AttachVirtualJoystick(&f);
    }
    real_pads = count_real_pads();
    controls_hidden = real_pads > 0;                            /* a controller already there at start */
    vjoy = id ? SDL_OpenJoystick(id) : NULL;
    fprintf(stderr, "usf: touch controls %s\n", vjoy ? "on (virtual gamepad)" : SDL_GetError());
}

/* ---- drawing ---- */
static GLuint prog, tex_btn[NB][2], tex_dpad, tex_arrow[4][2];
static GLint u_alpha;

static void disc(uint8_t *px, int n, int on) {               /* the ring and the inside, RGBA */
    float r = (float)n / 2 - 0.5f, c = ((float)n - 1) / 2;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float d = hypotf((float)x - c, (float)y - c);
            uint8_t *p = px + 4 * (y * n + x);
            if (d <= r && d > r - 2.2f) { p[0] = p[1] = p[2] = p[3] = 255; }
            else if (d <= r - 2.2f) {
                if (on) { p[0] = p[1] = p[2] = p[3] = 255; }
                else { p[0] = 10; p[1] = 12; p[2] = 30; p[3] = 140; }
            }
        }
}
static void icon_on(uint8_t *px, int n, const uint16_t *rows, int in, int ox, int oy, int rot, int dark) {
    for (int y = 0; y < in; y++)
        for (int x = 0; x < in; x++) {
            if (!(rows[y] >> x & 1)) continue;
            int tx = x, ty = y;                                 /* turned by rot quarter turns, clockwise */
            for (int k = 0; k < rot; k++) { int t = tx; tx = in - 1 - ty; ty = t; }
            uint8_t *p = px + 4 * ((oy + ty) * n + ox + tx);
            p[0] = p[1] = p[2] = dark ? 11 : 255;
            p[3] = 255;
        }
}
static GLuint upload(const uint8_t *px, int n) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, n, n, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}
static GLuint shader(GLenum kind, const char *src) {
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}
static void make_gl(void) {
    prog = glCreateProgram();
    glAttachShader(prog, shader(GL_VERTEX_SHADER, "attribute vec2 p; attribute vec2 t; varying vec2 v;"
                                                  "void main() { v = t; gl_Position = vec4(p, 0.0, 1.0); }"));
    glAttachShader(prog, shader(GL_FRAGMENT_SHADER, "precision mediump float; varying vec2 v; uniform sampler2D s;"
                                                    "uniform float a; void main() { gl_FragColor = texture2D(s, v) * a; }"));
    glBindAttribLocation(prog, 0, "p");
    glBindAttribLocation(prog, 1, "t");
    glLinkProgram(prog);
    u_alpha = glGetUniformLocation(prog, "a");
    uint8_t px[48 * 48 * 4];
    for (int b = 0; b < NB; b++)
        for (int on = 0; on < 2; on++) {
            memset(px, 0, sizeof px);
            disc(px, 32, b == B_EYE ? 0 : on);
            if (b == B_EYE) icon_on(px, 32, on ? ICON_EYE_OFF : ICON_EYE, 16, 8, 8, 0, 0);   /* [1]: hidden */
            else icon_on(px, 32, BTN[b].icon, 16, 8, 8, 0, on);
            tex_btn[b][on] = upload(px, 32);
        }
    memset(px, 0, sizeof px);
    disc(px, 48, 0);
    for (int y = 22; y < 26; y++)
        for (int x = 22; x < 26; x++) memset(px + 4 * (y * 48 + x), 255, 4);
    tex_dpad = upload(px, 48);
    for (int k = 0; k < 4; k++)
        for (int on = 0; on < 2; on++) {
            memset(px, 0, sizeof px);
            if (on) disc(px, 14, 1);
            icon_on(px, 14, ICON_ARROW, ICON_ARROW_N, 1, 1, k, on);
            tex_arrow[k][on] = upload(px, 14);
        }
}
static void quad(GLuint t, float cx, float cy, float r) {   /* window pixels -> clip space */
    float x0 = (cx - r) / (float)win_w * 2 - 1, x1 = (cx + r) / (float)win_w * 2 - 1;
    float y0 = 1 - (cy - r) / (float)win_h * 2, y1 = 1 - (cy + r) / (float)win_h * 2;
    const float v[] = {x0, y0, 0, 0, x1, y0, 1, 0, x0, y1, 0, 1, x1, y1, 1, 1};
    glBindTexture(GL_TEXTURE_2D, t);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, v);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, v + 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* a new GL context (the game remade its window): our program and textures are gone with the old one */
void touch_gl_lost(void);
void touch_gl_lost(void) { prog = 0; }

/* called before every swap (hle_gl.c) */
void touch_draw(void);
void touch_draw(void) {
    if (!enabled || !sk_window) return;
    SDL_GetWindowSizeInPixels(sk_window, &win_w, &win_h);
    int m = screen_mode();
    if (m != mode) {                                            /* a new kind of screen: let everything go */
        for (int b = 0; b < NB; b++) if (pressed[b]) { pressed[b] = 0; set_button(BTN[b].pad_button, 0); }
        int z[4] = {0};
        apply_dirs(z);
        memset(fingers, 0, sizeof fingers);
        memset(&gesture, 0, sizeof gesture);
        usf_log("touch: screen mode %d (state %u)\n", m, R32(0x00D3407Cu));
        mode = m;
    }
    if (pulse_button >= 0 && --pulse_frames <= 0) { set_button(pulse_button, 0); pulse_button = -1; }
    {   /* SK_FAKE_PAD_AT=<frame>: test, a second virtual gamepad plugged in while the game runs */
        static uint32_t f;
        const char *at = getenv("SK_FAKE_PAD_AT");
        if (at && ++f == (uint32_t)atoi(at)) {
            SDL_VirtualJoystickDesc d;
            SDL_INIT_INTERFACE(&d);
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            d.naxes = SDL_GAMEPAD_AXIS_COUNT;
            d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            d.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
            d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
            d.name = "Test controller";
            fprintf(stderr, "usf: test controller plugged in at frame %u: %u\n", f, (unsigned)SDL_AttachVirtualJoystick(&d));
        }
    }
    {   /* also counted now and then, in case a connection event did not reach us */
        static int tick;
        if (++tick % 60 == 0) {
            pads_changed(count_real_pads());
        }
    }
    if (controls_hidden) {                                      /* hidden: nothing held (only the eye is drawn) */
        for (int b = 0; b < NB; b++) if (pressed[b]) { pressed[b] = 0; set_button(BTN[b].pad_button, 0); }
        int z[4] = {0};
        apply_dirs(z);
        memset(fingers, 0, sizeof fingers);
    }
    {   /* SK_TAP=<frame>:<x>,<y> (fractions of the window): a simulated tap, for tests on the PC */
        static uint32_t f;
        unsigned at = 0;
        float x, y;
        f++;
        if (getenv("SK_TAP") && sscanf(getenv("SK_TAP"), "%u:%f,%f", &at, &x, &y) == 3 && at == f && mode == MODE_MENU) {
            fprintf(stderr, "usf: test tap %.2f,%.2f\n", x, y);
            menu_touch_tap(x * (float)win_w, y * (float)win_h);
        }
    }
    if (mode == MODE_MENU) { if (pulse_button < 0) menu_touch_frame(win_w, win_h); return; }
    /* the game's state */
    GLint program, abuf, ebuf, active, tex, fbo, vp[4], sc[4], bsrc_rgb, bdst_rgb, bsrc_a, bdst_a, beq_rgb, beq_a;
    GLint en[2], size[2], type[2], norm[2], stride[2], vbuf[2];
    GLboolean mask[4], blend, scissor, depth, stencil, cull;
    void *ptr[2];
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &abuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &ebuf);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetIntegerv(GL_SCISSOR_BOX, sc);
    glGetIntegerv(GL_BLEND_SRC_RGB, &bsrc_rgb); glGetIntegerv(GL_BLEND_DST_RGB, &bdst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &bsrc_a); glGetIntegerv(GL_BLEND_DST_ALPHA, &bdst_a);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &beq_rgb); glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &beq_a);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    blend = glIsEnabled(GL_BLEND); scissor = glIsEnabled(GL_SCISSOR_TEST); depth = glIsEnabled(GL_DEPTH_TEST);
    stencil = glIsEnabled(GL_STENCIL_TEST); cull = glIsEnabled(GL_CULL_FACE);
    for (int i = 0; i < 2; i++) {
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &en[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &norm[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &vbuf[i]);
        glGetVertexAttribPointerv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &ptr[i]);
    }
    /* ours */
    if (!prog) make_gl();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, win_w, win_h);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(1, 1, 1, 1);
    glUseProgram(prog);
    glUniform1f(u_alpha, alpha);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    float cx, cy, r;
    if (mode == MODE_PLAY && !controls_hidden) {
        rect_of(DPAD_SIZE, DPAD_X, DPAD_Y, &cx, &cy, &r);
        quad(tex_dpad, cx, cy, r);
        static const float off[4][2] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};
        for (int k = 0; k < 4; k++)                             /* same distance from the centre on every side */
            quad(tex_arrow[k][dirs[k]], cx + off[k][0] * r * 0.62f, cy + off[k][1] * r * 0.62f, r * 14.0f / 48.0f);
    }
    for (int b = 0; b < NB; b++) {
        if (!visible(b) || (controls_hidden && b != B_EYE)) continue;
        rect_of(BTN[b].size, BTN[b].x, BTN[b].y, &cx, &cy, &r);
        quad(tex_btn[b][b == B_EYE ? controls_hidden : pressed[b] > 0], cx, cy, r);
    }
    /* the game's state back */
    for (int i = 0; i < 2; i++) {
        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)vbuf[i]);
        glVertexAttribPointer((GLuint)i, size[i], (GLenum)type[i], (GLboolean)norm[i], stride[i], ptr[i]);
        if (en[i]) glEnableVertexAttribArray((GLuint)i); else glDisableVertexAttribArray((GLuint)i);
    }
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)abuf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)ebuf);
    glUseProgram((GLuint)program);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
    glActiveTexture((GLenum)active);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fbo);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    glScissor(sc[0], sc[1], sc[2], sc[3]);
    glBlendEquationSeparate((GLenum)beq_rgb, (GLenum)beq_a);
    glBlendFuncSeparate((GLenum)bsrc_rgb, (GLenum)bdst_rgb, (GLenum)bsrc_a, (GLenum)bdst_a);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (stencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
}
