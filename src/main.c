// Canvas LED: a tiny, fast LED layout + effects app for Windows.
// Hardware is reached through the OpenRGB SDK server (127.0.0.1:6742); this app owns the canvas,
// the effects and per-LED sampling. Plain Win32 + GDI, software-rendered into one DIB section.
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>   // SSE2: every x64 CPU has it

#define CW 320.0f           // canvas size in units; same space as SignalRGB so layouts import 1:1
#define CH 200.0f
#define PORT 6742
#define PROTO 4             // OpenRGB protocol we speak (layout of v5+ differs)
#define WM_NET (WM_APP + 1)
#define WM_FRAME (WM_APP + 2)
#define WM_TRAY (WM_APP + 3)     // tray icon callback
#define IDM_SHOW 1
#define IDM_EXIT 2
#define IDM_AUTOSTART 3
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif
#define MAX_SAVED 512
#define SLOW_FPS 30         // RAM and GPU: each frame is many slow transfers on a bus that fan and sensor tools share
// Everything is built with -O2; between these two, code that does not run every frame is built small instead.
#define SMALL_BEGIN _Pragma("clang attribute push(__attribute__((minsize)), apply_to = function)")
#define SMALL_END _Pragma("clang attribute pop")
enum { SOLID, WAVE, SWEEP, BREATHE, CYCLE, COMET, RIPPLE, SPIN, TWINKLE, FIRE, OCEAN, NFX };   // canvas-led.cfg stores these numbers: only add at the end

// Pure greys: the lights are the only color on screen, and nothing tints how you judge them.
#define C_BG     0x0e0e0eu
#define C_PANEL  0x191919u   // cards
#define C_RAISE  0x262626u   // buttons, hovered row
#define C_HOT    0x363636u   // hovered button, selected row
#define C_LINE   0x383838u   // dividers, empty slider track
#define C_TEXT   0xf2f2f2u
#define C_DIM    0xa0a0a0u
#define C_OFF    0x6a6a6au   // controls the current effect ignores

// Segoe Fluent Icons / Segoe MDL2 Assets code points (same in both)
#define IC_SAVE   L"\xE74E"
#define IC_SAVEAS L"\xE792"
#define IC_CHECK  L"\xE73E"
#define IC_OPEN   L"\xE838"
#define IC_HIDE   L"\xED1A"
#define IC_MINUS  L"\xE738"
#define IC_PLUS   L"\xE710"
#define IC_DOWN   L"\xE70D"
#define IC_RIGHT  L"\xE76C"
#define IC_CLOSE  L"\xE711"
#define IC_EDIT   L"\xE70F"

#define OWN 0x1000000u
#define ALIAS 64   // room for a name the user gives a device, with its end
typedef struct {
  char key[256];            // "device|location|zone" (or "...zone#k" for a component): persists placement
  wchar_t name[128];
  int ctrl, zone, led0, n;  // controller index, zone index, LED range in the controller's color array
  int lmin, lmax;           // resizable range (ARGB headers)
  int gw, gh;               // LED grid size before rotation
  uint16_t *gx, *gy;        // grid cell of each LED
  uint32_t *col;            // current color of each LED (0xRRGGBB)
  float x, y, sx, sy;       // top-left of the rotated box in canvas units; size of one grid cell
  int rot;                  // quarter turns clockwise
  int hidden;               // off the canvas; its LEDs are driven black
  int on;                   // selected; G.sel is the one selected last
  uint32_t own;             // its own static color; with OWN set it shows that instead of the effect
  wchar_t alias[ALIAS];     // the name the user gave it (empty: none), zeros after its end so undo can compare it
  int lab;                  // where the tag's text starts in name (skips "device: " on multi-zone devices)
  uint8_t *lm; int lw, lh;  // tag text as a coverage mask (NULL = render it on the next full paint)
  RECT lr; int shown;       // tag position; shown = it has a free spot of its own
} Item;

// A component (fan, strip) occupying the next n LEDs of a zone, with its own LED shape: "zone key#k".
typedef struct { char key[256]; wchar_t name[96]; int n, w, h, tried; uint16_t *xy; } Shape;

typedef struct { int n; uint32_t off; int slow; double next; } Ctrl;  // off: byte offset of its UPDATELEDS packet in frame; slow: gets at most SLOW_FPS, the next one from time next (ms)

typedef struct {
  SOCKET s; int nctrl, nitems; Ctrl *ctrls; Item *items;
  uint8_t *frame, *prev; uint32_t frame_len;
  uint32_t skip, proto;   // skip: bytes of an unwanted packet still to drop; proto: what the server offered, before our cap
  int again;   // the device list changed while it was being read
} Net;

typedef struct { char key[256]; float x, y, sx, sy; int rot, hidden; uint32_t own; wchar_t alias[ALIAS]; } Pose;   // an item's placement and name, by key
// One preset: every setting that belongs to an effect. Each effect has NPRE of them and comes back with the one last used.
#define NPRE 4
typedef struct { float speed, bright; uint32_t c1, c2; int rainbow, ang, flip; float px, py, size, fade; } Look;   // size, fade: see FX_SIZE, FX_FADE; ang: degrees, 0 right, 90 up; px, py: the point Ripple and Spin radiate from, 0..1
// Undo step: every setting plus the placement of every item, taken just before a change.
typedef struct { int effect, fps, slot[NFX]; Look look[NFX][NPRE]; int n; Pose *p; int load; } Snap;   // load: taken before a layout file was loaded
#define NUNDO 64

static const wchar_t *FX_NAME[NFX] = {L"Solid", L"Wave", L"Sweep", L"Breathe", L"Cycle", L"Comet", L"Ripple", L"Spin", L"Twinkle", L"Fire", L"Ocean Wave"};
static const uint8_t FX_COLORS[NFX] = {1, 0, 2, 2, 0, 2, 2, 0, 2, 0, 2};   // how many of the two colors each effect uses (Wave: both, once its switch is on)
static const uint8_t FX_BACK[NFX] = {[BREATHE] = 1, [COMET] = 1, [TWINKLE] = 1, [OCEAN] = 1};   // color 2 is the background, black unless chosen
// Two more sliders whose meaning depends on the effect, in canvas units or percent. No label: the effect has no such slider.
typedef struct { const wchar_t *label; float min, max, def; const wchar_t *unit; } Knob;
static const Knob FX_SIZE[NFX] = {[WAVE] = {L"Length", 60, 1000, 362, L""}, [COMET] = {L"Size", 0, 50, 0, L"%"}, [RIPPLE] = {L"Spacing", 20, 400, 80, L""},
                                  [TWINKLE] = {L"Size", 4, 60, 4, L""}, [FIRE] = {L"Width", 10, 120, 35, L""}, [OCEAN] = {L"Size", 0, 50, 15, L"%"}};
static const Knob FX_FADE[NFX] = {[WAVE] = {L"Saturation", 0, 100, 100, L"%"}, [SWEEP] = {L"Blend", 1, 100, 4, L"%"}, [BREATHE] = {L"Minimum", 0, 90, 0, L"%"},
                                  [CYCLE] = {L"Saturation", 0, 100, 100, L"%"}, [COMET] = {L"Fade", 5, 100, 45, L"%"}, [RIPPLE] = {L"Ring width", 10, 100, 100, L"%"},
                                  [SPIN] = {L"Saturation", 0, 100, 100, L"%"}, [TWINKLE] = {L"Density", 5, 100, 25, L"%"}, [FIRE] = {L"Height", 25, 200, 100, L"%"},
                                  [OCEAN] = {L"Fade", 5, 100, 90, L"%"}};
static const uint8_t FX_ANGLE[NFX] = {[WAVE] = 1, [SWEEP] = 1, [COMET] = 1, [FIRE] = 1, [OCEAN] = 1};   // moves in a direction, Look.ang
static const wchar_t *FX_FLIP[NFX] = {[WAVE] = L"Two colors", [SWEEP] = L"One way", [CYCLE] = L"Reverse", [RIPPLE] = L"Reverse", [SPIN] = L"Reverse"};   // what Look.flip does to it

static struct {
  HWND hwnd; float s; int W, H;
  HDC mdc; HBITMAP bmp; HFONT f_ui, f_small, f_title, f_cap, f_icon, f_mark;
  int effect, fps, slot[NFX]; Look look[NFX][NPRE]; double t[NFX][NPRE]; LARGE_INTEGER qpf, last;   // slot: the preset each effect uses; t: its own clock, so a frozen one stays put
  Net net; int connecting, nctrl_seen, launched; DWORD last_try; double last_send; unsigned tick;
  int sel, drag, slider, hover, full, tracking, was_sel, moved, in_list; float dox, doy;   // in_list: the selection was last made in the device list, so Up/Down walk it
  RECT box;                             // selection box being dragged out (G.drag 3), from the point dox, doy
  Item *blink; DWORD blink_at;          // device just clicked on the canvas: it flashes blue while every other LED is off
  RECT top, panel, info, canvas, fxr[NFX], slotr[NPRE], spd, brt, fpsr, pxr, pyr, sizer, fader, angr, flipr, colr, sw1, sw2, rbw, list, savebtn, asbtn, loadbtn;
  RECT view, sec[3]; int closed, scroll, total;   // the panel's cards (FXS, SETS, DEVS) and the window they scroll in; closed: one bit per folded card; total: their height
  RECT grip; int side;                  // the strip that drags the panel wider, and the width asked for, in 96 dpi pixels (0: the narrowest)
  RECT snapr; int snap;                 // the Snap to grid switch under the canvas, and whether it is on
  RECT dock, dockx, namer, fld[4], rotr[4], colbtn, folr, minus, plus, visr;   // properties of the selected device, below the cards
  int edit; wchar_t ebuf[ALIAS];        // the field being typed into (420 + i, 424 the name, 0 = none) and the text so far; empty: the old value is still selected
  int typed;                            // the name has been typed into: an empty ebuf then means no name of its own
  RECT pop, svr, hur, pre[8], hexr; int pick; float ph, ps, pv;   // color picker popover: which color (1/2, 3 + k: device k's own, 0 = closed), its HSV
  int row_h;
  Pose saved[MAX_SAVED]; int nsaved;
  Snap undo[NUNDO], redo[NUNDO]; int nundo, nredo;   // redo: what the undos since the last change stepped back from
  Shape *shapes; int nshapes;
  wchar_t file[MAX_PATH]; int edited;   // the layout file Save writes to ("" = none yet), and whether it is behind what is on screen
  DWORD saved_at;                       // tick of the last Save, while its button still says so (0 = it does not)
  DWORD launch_at;                      // tick from which OpenRGB may be started
  int dirty; DWORD dirty_at; char sel_key[256]; volatile LONG frame_pending;
} G;

static uint32_t *P; static int PW, PH;   // back buffer pixels (0x00RRGGBB, top-down)
static RECT CLIP;                        // drawing outside this is dropped
enum { FXS, SETS, DEVS };                // the cards, in order; canvas-led.cfg stores these as bits
static int quitting;                     // set by the tray Exit item; otherwise closing the window only hides it

static Look *look(int e) { return &G.look[e][G.slot[e]]; }
static Look *cur(void) { return look(G.effect); }
static double *clk(void) { return &G.t[G.effect][G.slot[G.effect]]; }
static int S(float v) { return (int)(v * G.s + 0.5f); }
static float clampf(float v, float a, float b) { return v > a ? v < b ? v : b : a; }   // NaN (a layout file can say "nan") becomes a
static int mini(int a, int b) { return a < b ? a : b; }
static int maxi(int a, int b) { return a > b ? a : b; }
static int clampi(int v, int a, int b) { return maxi(a, mini(v, b)); }   // a wins when the range is empty

#define GRID 2   // canvas units; the canvas divides evenly into it, and while snapping shows every fifth step as a dot
static float snap(float v) { return G.snap ? roundf(v / GRID) * GRID : v; }

// ---------------------------------------------------------------- colors & effects
#define RGB3(r, g, b) (((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
static float fr(float x) { return x - floorf(x); }
static uint32_t hue(float h) {
  h = fr(h) * 6.f; int i = (int)h; uint8_t up = (uint8_t)((h - i) * 255.f), dn = 255 - up;
  switch (i) { case 0: return RGB3(255, up, 0); case 1: return RGB3(dn, 255, 0); case 2: return RGB3(0, 255, up);
               case 3: return RGB3(0, dn, 255); case 4: return RGB3(up, 0, 255); default: return RGB3(255, 0, dn); }
}
static inline uint32_t lerp8(uint32_t a, uint32_t b, uint32_t ka) {  // ka in 0..256 is a's weight
  uint32_t kb = 256 - ka;
  return ((((a & 0xff00ffu) * ka + (b & 0xff00ffu) * kb) >> 8) & 0xff00ffu) | ((((a & 0xff00u) * ka + (b & 0xff00u) * kb) >> 8) & 0xff00u);
}
static uint32_t mix(uint32_t a, uint32_t b, float k) { return lerp8(a, b, (uint32_t)(k * 256.f)); }
static uint32_t dim(uint32_t c, float k) { return mix(c, 0, clampf(k, 0, 1)); }
static COLORREF cref(uint32_t c) { return RGB(c >> 16 & 255, c >> 8 & 255, c & 255); }

static uint32_t rnd(int x, int y) {   // 16 random bits, always the same ones for the same cell
  uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u; h = (h ^ h >> 13) * 1274126177u; return h >> 16;
}
static float noise(float x, float y) {   // smooth random field in 0..1, one bump per unit
  int i = (int)floorf(x), j = (int)floorf(y); float a = x - i, b = y - j; a *= a * (3 - 2 * a); b *= b * (3 - 2 * b);
  float p = rnd(i, j) * (1 - a) + rnd(i + 1, j) * a, q = rnd(i, j + 1) * (1 - a) + rnd(i + 1, j + 1) * a;
  return (p * (1 - b) + q * b) / 65536.f;
}

static void fx_defaults(void) {   // also what layouts from before these settings look like: Wave then leaned 16 degrees down
  memset(G.slot, 0, sizeof G.slot); memset(G.t, 0, sizeof G.t);
  for (int e = 0; e < NFX; e++) for (int i = 0; i < NPRE; i++) G.look[e][i] = (Look){1, 1, e == OCEAN ? 0x38b6ff : 0x00e5ff, FX_BACK[e] ? 0 : 0xff2d95, 0, e == WAVE ? 344 : e == FIRE ? 90 : 0, 0, 0.5f, 0.5f, FX_SIZE[e].def, FX_FADE[e].def};
}

// One function drives the preview, the hardware and the tiles: color of effect e at canvas point (u,v) in [0,1], time t.
static uint32_t fx(int e, float u, float v, float t) {
  static int deg = -1; static float co, si;   // of the last angle used: trigonometry once per frame, not per pixel
  const Look *l = look(e);
  if (deg != l->ang) { deg = l->ang; co = cosf(deg * 0.0174533f); si = sinf(deg * 0.0174533f); }
  uint32_t c = l->rainbow ? hue(t * 0.05f) : l->c1;
  float x = (u - 0.5f) * CW, y = (v - 0.5f) * CH, along = x * co - y * si, across = x * si + y * co;   // canvas units from the middle
  float a = along / (fabsf(co) * CW + fabsf(si) * CH) + 0.5f, r = l->flip ? -t : t, w = l->fade / 100.f;   // a: 0..1 from where the effect enters the canvas to where it leaves
  switch (e) {
  case SOLID: return c;
  case WAVE: { float p = along / l->size - t * 0.25f; return mix(l->flip ? mix(c, l->c2, fabsf(fr(p) * 2 - 1)) : hue(p), 0xffffff, w); }
  case SWEEP: {   // an edge between the colors: back and forth, or one way with the colors taking turns
    float q = t * 0.4f, h = fr(q * 0.5f), p = l->flip ? fr(q) : fabsf(h * 2.f - 1.f), m = fmaxf(0.05f, w / 2);   // m: how far the edge runs past the canvas, so it clears it
    float k = clampf((p * (1 + 2 * m) - m - a) / w + 0.5f, 0, 1);
    return mix(c, l->c2, l->flip && h >= 0.5f ? 1 - k : k);
  }
  case BREATHE: return mix(c, l->c2, w + (1 - w) * (0.5f - 0.5f * cosf(t * 2.2f)));
  case OCEAN:   // a comet at half speed that surges and lingers: the three swells only line up again after 10 minutes, and together stay under the 0.5 that would turn it back
    t = t * 0.5f + 0.5f * sinf(t * 0.4f) + 0.2f * sinf(t * 0.73f) + 0.07f * sinf(t * 1.37f);   // fall through
  case COMET: { float k = clampf(1 - (fr(t * 0.35f - a) - l->size / 100.f) / w, 0, 1); return mix(c, l->c2, k * k); }   // a bright head with a fading tail
  case RIPPLE: {
    float i = (u - l->px) * CW, j = (v - l->py) * CH, k = fabsf(fr(sqrtf(i * i + j * j) / l->size - r * 0.4f) * 2 - 1);
    return mix(c, l->c2, clampf(1 - (1 - k) / w, 0, 1));
  }
  case SPIN: return mix(hue(atan2f((v - l->py) * CH, (u - l->px) * CW) / 6.2832f - r * 0.25f), 0xffffff, w);
  case TWINKLE: {   // each cell lights up for its share (w) of its own cycle
    uint32_t n = rnd((int)(u * CW / l->size), (int)(v * CH / l->size));
    return mix(c, l->c2, clampf(1 - 2 / w * fabsf(fr(t * (0.2f + (n & 255) / 1024.f) + (n >> 8) / 256.f) - 0.5f), 0, 1));
  }
  case FIRE: {   // rising noise that cools along the direction: white-yellow, orange, red, black
    float h = clampf(noise(across / l->size, a * 3 - t * 1.6f) * 0.9f + 0.52f - a * 1.05f / w, 0, 1) * 3;
    return RGB3((int)(clampf(h * 1.3f, 0, 1) * 255), (int)(clampf(h - 1, 0, 1) * 200), (int)(clampf(h - 2.2f, 0, 1) * 120));
  }
  default: return mix(hue(r * 0.08f), 0xffffff, w);
  }
}

// ---------------------------------------------------------------- item geometry
static void isize(const Item *it, float *w, float *h) {
  float W = it->gw * it->sx, H = it->gh * it->sy;
  if (it->rot & 1) { *w = H; *h = W; } else { *w = W; *h = H; }
}
static void led_pos(const Item *it, int i, float *ox, float *oy) {
  float ux = (it->gx[i] + .5f) * it->sx, uy = (it->gy[i] + .5f) * it->sy, W = it->gw * it->sx, H = it->gh * it->sy, px, py;
  switch (it->rot & 3) {
  case 0: px = ux; py = uy; break;
  case 1: px = H - uy; py = ux; break;
  case 2: px = W - ux; py = H - uy; break;
  default: px = uy; py = W - ux; break;
  }
  *ox = it->x + px; *oy = it->y + py;
}
static void clamp_item(Item *it) {
  float w, h; isize(it, &w, &h);
  it->x = fmaxf(0, fminf(it->x, CW - w)); it->y = fmaxf(0, fminf(it->y, CH - h));
}
static RECT box_px(float x, float y, float w, float h) {
  float ppu = (G.canvas.right - G.canvas.left) / CW;
  RECT r = {G.canvas.left + lroundf(x * ppu), G.canvas.top + lroundf(y * ppu), 0, 0};
  r.right = r.left + maxi(lroundf(w * ppu), 4); r.bottom = r.top + maxi(lroundf(h * ppu), 4);
  return r;
}
static RECT item_px(const Item *it) { float w, h; isize(it, &w, &h); return box_px(it->x, it->y, w, h); }
static void default_scale(Item *it) {
  int big = maxi(it->gw, it->gh);
  it->sx = it->sy = big == 1 ? 10.f : fminf(5.f, 160.f / big);
}

SMALL_BEGIN
// ---------------------------------------------------------------- selection
#define EACH_SEL(it) for (Item *it = G.net.items; it < G.net.items + G.net.nitems; it++) if (it->on)
static int nsel(void) { int n = 0; EACH_SEL(it) n++; return n; }
static void select_only(int k) { EACH_SEL(it) it->on = 0; G.sel = k; if (k >= 0) G.net.items[k].on = 1; }
static void select_toggle(int k) {
  if ((G.net.items[k].on ^= 1)) G.sel = k;
  else if (G.sel == k) { G.sel = -1; EACH_SEL(it) G.sel = (int)(it - G.net.items); }
}
static void hide_sel(void) {   // hides them all; shows them once all are hidden
  int hide = 0; EACH_SEL(it) hide |= !it->hidden;
  EACH_SEL(it) it->hidden = hide;
}
static int sel_box(float *x, float *y, float *w, float *h) {   // the box around the selected devices on the canvas; 0 = there are none
  float x1 = -1e9f, y1 = -1e9f; int n = 0; *x = *y = 1e9f;
  EACH_SEL(it) if (!it->hidden) { isize(it, w, h); *x = fminf(*x, it->x); *y = fminf(*y, it->y); x1 = fmaxf(x1, it->x + *w); y1 = fmaxf(y1, it->y + *h); n++; }
  *w = x1 - *x; *h = y1 - *y; return n;
}
static void move_sel(float dx, float dy) {   // stops as one at the canvas edges, so the devices keep their arrangement
  float x, y, w, h; if (!sel_box(&x, &y, &w, &h)) return;
  dx = fmaxf(0, fminf(x + dx, CW - w)) - x; dy = fmaxf(0, fminf(y + dy, CH - h)) - y;
  EACH_SEL(it) if (!it->hidden) { it->x += dx; it->y += dy; }
}
// Scales the devices and the gaps between them, keeping the point ox, oy still. All stop together at the first limit one reaches.
static void scale_sel(float ox, float oy, float kx, float ky, int uniform) {
  float x, y, w, h; if (!sel_box(&x, &y, &w, &h)) return;
  float lox = 0, loy = 0, hix = CW / w, hiy = CH / h;
  EACH_SEL(it) if (!it->hidden) {   // on a quarter turn the box's width spans the grid's rows
    float a = it->rot & 1 ? it->sy : it->sx, b = it->rot & 1 ? it->sx : it->sy;
    lox = fmaxf(lox, 0.2f / a); hix = fminf(hix, 60.f / a); loy = fmaxf(loy, 0.2f / b); hiy = fminf(hiy, 60.f / b);
  }
  kx = clampf(kx, fminf(lox, 1), fmaxf(hix, 1)); ky = clampf(ky, fminf(loy, 1), fmaxf(hiy, 1));   // never jumps when already past a limit
  if (uniform) kx = ky = kx > 1 ? fminf(kx, ky) : fmaxf(kx, ky);
  EACH_SEL(it) if (!it->hidden) {
    it->x = ox + (it->x - ox) * kx; it->y = oy + (it->y - oy) * ky;
    it->sx *= it->rot & 1 ? ky : kx; it->sy *= it->rot & 1 ? kx : ky;
  }
  move_sel(0, 0);
}

// The X, Y, W, H fields of the properties card: the box around the selection, so they work on several devices too.
static void set_field(int i, float v) {
  float b[4]; if (!sel_box(b, b + 1, b + 2, b + 3)) return;
  if (i < 2) move_sel(i ? 0 : v - b[0], i ? v - b[1] : 0);
  else scale_sel(b[0], b[1], i == 2 ? v / b[2] : 1, i == 3 ? v / b[3] : 1, 0);
}

// ---------------------------------------------------------------- persistence
// canvas-led.cfg, tab separated:  effect|speed|bright|c1|c2|rainbow <v>
//   (those describe the effect in use; alone, as in older files, they set every preset of every effect)
//   preset <effect> <slot> <last used> <speed bright c1 c2 rainbow angle flip px py t size fade>   (t: the moment a preset at speed 0 stands still at)
//   item  <x> <y> <sx> <sy> <rot> [<hidden>] <key>   (hidden is absent in older files)
//   own   <color> <key>                           (a device that shows its own static color, not the effect)
//   name  <name> <key>                            (the name the user gave a device)
//   shape <key> <name> <w> <h> <x,y x,y ...>      (LED coords in physical order)
//   file  <edited> <path>                         (canvas-led.cfg only: the layout file that was open)
//   closed <bits>                                 (canvas-led.cfg only: the folded cards)
//   snap   <0|1>                                  (canvas-led.cfg only: the Snap to grid switch)
static int find_saved(const char *key) {
  for (int i = 0; i < G.nsaved; i++) if (!strcmp(G.saved[i].key, key)) return i;
  return -1;
}
static void get_pose(const Item *it, Pose *p) {
  memcpy(p->key, it->key, sizeof p->key); p->x = it->x; p->y = it->y; p->sx = it->sx; p->sy = it->sy; p->rot = it->rot; p->hidden = it->hidden; p->own = it->own; memcpy(p->alias, it->alias, sizeof p->alias);
}
static void put_pose(Item *it, const Pose *p) {
  it->x = p->x; it->y = p->y; it->sx = p->sx; it->sy = p->sy; it->rot = p->rot; it->hidden = p->hidden; it->own = p->own; clamp_item(it);
  memcpy(it->alias, p->alias, sizeof it->alias); free(it->lm); it->lm = NULL;   // the tag is drawn again with the name
}
static void remember_all(void) {
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; int i = find_saved(it->key);
    if (i < 0) { if (G.nsaved == MAX_SAVED) continue; i = G.nsaved++; }
    get_pose(it, &G.saved[i]);
  }
}
static void cfg_path(wchar_t *p, const wchar_t *name) {
  GetModuleFileNameW(NULL, p, MAX_PATH); wcscpy(wcsrchr(p, L'\\') + 1, name);
}
static int save_cfg_to(const wchar_t *path, int own) {   // own: canvas-led.cfg, which also remembers the open layout file
  wchar_t tmp[MAX_PATH + 32];
  if (wcslen(path) >= MAX_PATH) return 0;
  wcscpy(tmp, path); wcscat(tmp, L".tmp");
  remember_all();
  FILE *f = _wfopen(tmp, L"w"); if (!f) return 0;
  fprintf(f, "effect\t%d\nspeed\t%.3f\nbright\t%.3f\nc1\t%06x\nc2\t%06x\nrainbow\t%d\nfps\t%d\n", G.effect, cur()->speed, cur()->bright, cur()->c1, cur()->c2, cur()->rainbow, G.fps);
  for (int e = 0; e < NFX; e++) for (int i = 0; i < NPRE; i++) {
    const Look *l = &G.look[e][i];
    fprintf(f, "preset\t%d\t%d\t%d\t%.3f %.3f %06x %06x %d %d %d %.3f %.3f %.6f %.0f %.0f\n", e, i, G.slot[e] == i, l->speed, l->bright, l->c1, l->c2, l->rainbow, l->ang, l->flip, l->px, l->py, l->speed ? 0 : G.t[e][i], l->size, l->fade);
  }
  for (int i = 0; i < G.nsaved; i++)
    fprintf(f, "item\t%.2f\t%.2f\t%.3f\t%.3f\t%d\t%d\t%s\n", G.saved[i].x, G.saved[i].y, G.saved[i].sx, G.saved[i].sy, G.saved[i].rot, G.saved[i].hidden, G.saved[i].key);
  for (int i = 0; i < G.nsaved; i++) if (G.saved[i].own & OWN) fprintf(f, "own\t%06x\t%s\n", G.saved[i].own & 0xffffff, G.saved[i].key);
  for (int i = 0; i < G.nsaved; i++) if (G.saved[i].alias[0]) {
    char nm[ALIAS * 3]; WideCharToMultiByte(CP_UTF8, 0, G.saved[i].alias, -1, nm, sizeof nm, NULL, NULL);
    fprintf(f, "name\t%s\t%s\n", nm, G.saved[i].key);
  }
  for (int i = 0; i < G.nshapes; i++) {
    Shape *s = &G.shapes[i]; char nm[300];
    WideCharToMultiByte(CP_UTF8, 0, s->name, -1, nm, sizeof nm, NULL, NULL);
    fprintf(f, "shape\t%s\t%s\t%d\t%d\t", s->key, nm, s->w, s->h);
    for (int k = 0; k < s->n; k++) fprintf(f, "%d,%d%s", s->xy[2 * k], s->xy[2 * k + 1], k + 1 < s->n ? " " : "");
    fputc('\n', f);
  }
  if (own) fprintf(f, "closed\t%d\nsnap\t%d\nside\t%d\n", G.closed, G.snap, G.side);
  if (own && G.file[0]) {
    char u[MAX_PATH * 3]; WideCharToMultiByte(CP_UTF8, 0, G.file, -1, u, sizeof u, NULL, NULL);
    fprintf(f, "file\t%d\t%s\n", G.edited, u);
  }
  // write-then-rename so a crash mid-save never corrupts the layout
  return !fclose(f) && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
}
static void save_cfg(void) {
  wchar_t path[MAX_PATH + 32]; cfg_path(path, L"canvas-led.cfg");
  save_cfg_to(path, 1); G.dirty = 0;
}
#define EVERY_LOOK(set) for (int e = 0; e < NFX; e++) for (int i = 0; i < NPRE; i++) { Look *l = &G.look[e][i]; set; }
static void load_cfg(const wchar_t *path, int own) {
  FILE *f = _wfopen(path, L"r"); if (!f) return;
  static char ln[16384]; char *v[8]; int old = 1;   // old: no preset lines seen yet
  while (fgets(ln, sizeof ln, f)) {
    ln[strcspn(ln, "\r\n")] = 0;
    int n = 0; for (char *p = strtok(ln, "\t"); p && n < 8; p = strtok(NULL, "\t")) v[n++] = p;
    if (n < 2) continue;
    if (!strcmp(v[0], "effect")) { G.effect = clampi(atoi(v[1]), 0, NFX - 1); fx_defaults(); }
    else if (!strcmp(v[0], "speed")) { float k = clampf((float)atof(v[1]), 0, 3.f); EVERY_LOOK(l->speed = k) }
    else if (!strcmp(v[0], "bright")) { float k = clampf((float)atof(v[1]), 0, 1); EVERY_LOOK(l->bright = k) }
    else if (!strcmp(v[0], "c1")) { uint32_t c = strtoul(v[1], NULL, 16) & 0xffffff; EVERY_LOOK(l->c1 = c) }
    else if (!strcmp(v[0], "c2")) { uint32_t c = strtoul(v[1], NULL, 16) & 0xffffff; EVERY_LOOK(if (!FX_BACK[e]) l->c2 = c) }
    else if (!strcmp(v[0], "rainbow")) { int on = atoi(v[1]) != 0; EVERY_LOOK(l->rainbow = on) }
    else if (!strcmp(v[0], "preset") && n == 5) {
      int e = atoi(v[1]), i = atoi(v[2]); Look l; float t;
      if (old) { old = 0; fx_defaults(); }   // the single settings above are for old layouts: an effect newer than this file starts from its own defaults
      if (e < 0 || e >= NFX || i < 0 || i >= NPRE) continue;
      const Knob *a = &FX_SIZE[e], *b = &FX_FADE[e];
      if (sscanf(v[4], "%f %f %x %x %d %d %d %f %f %f %f %f", &l.speed, &l.bright, &l.c1, &l.c2, &l.rainbow, &l.ang, &l.flip, &l.px, &l.py, &t, &l.size, &l.fade) != 12) continue;
      G.look[e][i] = (Look){clampf(l.speed, 0, 3), clampf(l.bright, 0, 1), l.c1 & 0xffffff, l.c2 & 0xffffff, l.rainbow != 0, clampi(l.ang, 0, 360), l.flip != 0,
                            clampf(l.px, 0, 1), clampf(l.py, 0, 1), clampf(l.size, a->min, a->max), clampf(l.fade, b->min, b->max)};
      G.t[e][i] = clampf(t, 0, 1e6f); if (atoi(v[3])) G.slot[e] = i;
    }
    else if (!strcmp(v[0], "fps")) G.fps = clampi(atoi(v[1]), 10, 144);
    // only from our own file: a layout from someone else must not choose where Save writes
    else if (own && !strcmp(v[0], "file") && n == 3) { G.edited = atoi(v[1]) != 0; if (!MultiByteToWideChar(CP_UTF8, 0, v[2], -1, G.file, MAX_PATH)) G.file[0] = 0; }
    else if (own && !strcmp(v[0], "closed")) G.closed = atoi(v[1]) & 7;
    else if (own && !strcmp(v[0], "snap")) G.snap = atoi(v[1]) != 0;
    else if (own && !strcmp(v[0], "side")) G.side = clampi(atoi(v[1]), 0, 9999);
    else if (!strcmp(v[0], "item") && (n == 7 || n == 8) && G.nsaved < MAX_SAVED) {
      typeof(G.saved[0]) *s = &G.saved[G.nsaved++]; memset(s, 0, sizeof *s);
      s->x = (float)atof(v[1]); s->y = (float)atof(v[2]); s->sx = clampf((float)atof(v[3]), 0.2f, 60.f);
      s->sy = clampf((float)atof(v[4]), 0.2f, 60.f); s->rot = atoi(v[5]) & 3; s->hidden = n == 8 && atoi(v[6]); s->own = 0xffffff; snprintf(s->key, sizeof s->key, "%s", v[n - 1]);
    } else if (!strcmp(v[0], "own") && n == 3) {
      int i = find_saved(v[2]); if (i >= 0) G.saved[i].own = OWN | (strtoul(v[1], NULL, 16) & 0xffffff);
    } else if (!strcmp(v[0], "name") && n == 3) {
      int i = find_saved(v[2]); if (i >= 0) { MultiByteToWideChar(CP_UTF8, 0, v[1], -1, G.saved[i].alias, ALIAS); G.saved[i].alias[ALIAS - 1] = 0; }
    } else if (!strcmp(v[0], "shape") && n == 6) {
      Shape *sh = realloc(G.shapes, (G.nshapes + 1) * sizeof(Shape)); if (!sh) break;
      G.shapes = sh; sh = &sh[G.nshapes]; memset(sh, 0, sizeof *sh);
      snprintf(sh->key, sizeof sh->key, "%s", v[1]); MultiByteToWideChar(CP_UTF8, 0, v[2], -1, sh->name, 96); sh->name[95] = 0;   // a name that does not fit is left unterminated
      sh->w = clampi(atoi(v[3]), 1, 4096); sh->h = clampi(atoi(v[4]), 1, 4096);
      sh->xy = malloc(4 * 1024 + 4);
      for (char *p = v[5]; sh->xy && *p && sh->n < 1024;) {
        int x, y, used; if (sscanf(p, "%d,%d%n", &x, &y, &used) != 2) break;
        sh->xy[2 * sh->n] = (uint16_t)clampi(x, 0, sh->w - 1); sh->xy[2 * sh->n + 1] = (uint16_t)clampi(y, 0, sh->h - 1);
        sh->n++; p += used; while (*p == ' ') p++;
      }
      if (sh->n) G.nshapes++; else free(sh->xy);
    }
  }
  fclose(f);
}
static void touch(void) { G.dirty = G.edited = 1; G.dirty_at = GetTickCount(); }
static void mark_dirty(void) { touch(); while (G.nredo) free(G.redo[--G.nredo].p); }   // a new change: there is nothing left to redo

// ---------------------------------------------------------------- undo
static void snap_take(Snap *s) {
  *s = (Snap){G.effect, G.fps, .n = G.net.nitems, .p = calloc(G.net.nitems + 1, sizeof(Pose))};
  memcpy(s->slot, G.slot, sizeof s->slot); memcpy(s->look, G.look, sizeof s->look);
  if (!s->p) s->n = 0;
  for (int k = 0; k < s->n; k++) get_pose(&G.net.items[k], &s->p[k]);
}
static int snap_eq(const Snap *a, const Snap *b) {
  return a->effect == b->effect && a->fps == b->fps && !memcmp(a->slot, b->slot, sizeof a->slot) && !memcmp(a->look, b->look, sizeof a->look) && a->n == b->n && !memcmp(a->p, b->p, a->n * sizeof(Pose));
}
static void snap_push(Snap *to, int *n) {
  if (*n == NUNDO) { free(to[0].p); memmove(to, to + 1, (NUNDO - 1) * sizeof(Snap)); --*n; }
  snap_take(&to[(*n)++]);
}
// Call just before a change. Repeats of one kind (wheel ticks, arrow nudges) within 0.7 s fold into one step; kind 0 never folds.
static int last_kind;
static void checkpoint(int kind) {
  static DWORD last_at; DWORD now = GetTickCount();
  int fold = kind && kind == last_kind && now - last_at < 700;
  last_kind = kind; last_at = now;
  if (fold) return;
  snap_push(G.undo, &G.nundo);
}
static int step(Snap *from, int *nfrom, Snap *to, int *nto) {  // restores the newest step that differs from now (clicks that changed nothing are skipped) and keeps now in the other list
  Snap cur; snap_take(&cur); int done = 0; last_kind = 0;   // the next wheel tick or nudge starts a step of its own
  while (*nfrom && !done) {
    Snap *s = &from[--*nfrom];
    if (s->load) { G.file[0] = 0; G.dirty = 1; }   // back before a load: Save must not put the older layout into the loaded file
    if (!snap_eq(s, &cur)) {
      snap_push(to, nto);
      G.effect = s->effect; G.fps = s->fps; memcpy(G.slot, s->slot, sizeof G.slot); memcpy(G.look, s->look, sizeof G.look);
      for (int i = 0; i < s->n; i++)
        for (int k = 0; k < G.net.nitems; k++) if (!strcmp(G.net.items[k].key, s->p[i].key)) { put_pose(&G.net.items[k], &s->p[i]); break; }
      touch(); done = 1;
    }
    free(s->p);
  }
  free(cur.p);
  return done;
}
static int undo_step(void) { return step(G.undo, &G.nundo, G.redo, &G.nredo); }
static int redo_step(void) { return step(G.redo, &G.nredo, G.undo, &G.nundo); }

// ---------------------------------------------------------------- OpenRGB SDK client
static int send_all(SOCKET s, const void *b, int n) {
  for (const char *p = b; n > 0;) { int k = send(s, p, n, 0); if (k <= 0) return 0; p += k; n -= k; }
  return 1;
}
static int send_pkt(SOCKET s, uint32_t dev, uint32_t id, const void *data, uint32_t len) {
  uint8_t h[16]; memcpy(h, "ORGB", 4); memcpy(h + 4, &dev, 4); memcpy(h + 8, &id, 4); memcpy(h + 12, &len, 4);
  return send_all(s, h, 16) && (!len || send_all(s, data, (int)len));
}
static int recv_all(SOCKET s, void *b, uint32_t n) {
  for (char *p = b; n > 0;) { int k = recv(s, p, (int)n, 0); if (k <= 0) return 0; p += k; n -= k; }
  return 1;
}
static uint8_t *recv_pkt(SOCKET s, uint32_t want, uint32_t *len, int *again) {  // skips unrelated packets; again: set when one says the device list changed
  for (;;) {
    uint8_t h[16]; uint32_t id, n;
    if (!recv_all(s, h, 16) || memcmp(h, "ORGB", 4)) return NULL;
    memcpy(&id, h + 8, 4); memcpy(&n, h + 12, 4);
    if (n > (16u << 20)) return NULL;
    uint8_t *b = malloc(n + 1);
    if (!b || (n && !recv_all(s, b, n))) { free(b); return NULL; }
    if (id == want) { *len = n; return b; }
    if (id == 100) *again = 1;
    free(b);
  }
}

typedef struct { const uint8_t *p; uint32_t n, i; int bad; } Rd;  // bounds-checked reader: server data is untrusted
static int need(Rd *r, uint32_t k) { if (r->bad || r->n - r->i < k) r->bad = 1; return !r->bad; }
static uint32_t rd32(Rd *r) { uint32_t v = 0; if (need(r, 4)) { memcpy(&v, r->p + r->i, 4); r->i += 4; } return v; }
static uint16_t rd16(Rd *r) { uint16_t v = 0; if (need(r, 2)) { memcpy(&v, r->p + r->i, 2); r->i += 2; } return v; }
static void skip(Rd *r, uint32_t k) { if (need(r, k)) r->i += k; }
static void rdstr(Rd *r, char *o, int cap) {
  uint16_t k = rd16(r); o[0] = 0;
  if (!need(r, k)) return;
  int m = k < cap ? k : cap - 1; memcpy(o, r->p + r->i, m); o[m] = 0; r->i += k;
  for (char *c = o; *c; c++) if (*c == '\n' || *c == '\r' || *c == '\t' || *c == '|' || *c == '#') *c = ' ';
}

static Item *push_item(Item **items, int *n) {
  Item *a = realloc(*items, (*n + 1) * sizeof(Item)); if (!a) return NULL;
  *items = a; memset(&a[*n], 0, sizeof(Item)); a[*n].own = 0xffffff; return &a[(*n)++];
}
static const wchar_t *item_name(const Item *it) { return it->alias[0] ? it->alias : it->name + it->lab; }
static void free_item(Item *it) { free(it->gx); free(it->gy); free(it->col); free(it->lm); }
static void add_item(Net *n, int ctrl, const char *dev, const char *loc, const char *zone, int nzones, int zi, int led0,
                     uint32_t cnt, uint32_t lmin, uint32_t lmax, int type, uint32_t mh, uint32_t mw, const uint8_t *map) {
  Item *it = push_item(&n->items, &n->nitems); if (!it) return;
  snprintf(it->key, sizeof it->key, "%s|%s|%s", dev, loc, zone);
  char nm[120]; if (nzones > 1) snprintf(nm, sizeof nm, "%s: %s", dev, zone); else snprintf(nm, sizeof nm, "%s", dev);
  MultiByteToWideChar(CP_UTF8, 0, nm, -1, it->name, 128);
  if (nzones > 1) { int d = MultiByteToWideChar(CP_UTF8, 0, dev, -1, NULL, 0) + 1; if (d < (int)wcslen(it->name)) it->lab = d; }
  it->ctrl = ctrl; it->zone = zi; it->led0 = led0; it->n = (int)cnt; it->lmin = (int)lmin; it->lmax = (int)lmax;
  it->gx = calloc(cnt + 1, 2); it->gy = calloc(cnt + 1, 2); it->col = calloc(cnt + 1, 4);
  if (!it->gx || !it->gy || !it->col) { free_item(it); n->nitems--; return; }
  if (type == 2 && map && mw && mh && mw <= 4096 && mh <= 4096) {
    it->gw = (int)mw; it->gh = (int)mh;
    for (uint32_t y = 0; y < mh; y++) for (uint32_t x = 0; x < mw; x++) {
      uint32_t v; memcpy(&v, map + 4 * (y * mw + x), 4);
      if (v < cnt) { it->gx[v] = (uint16_t)x; it->gy[v] = (uint16_t)y; }
    }
  } else {
    it->gw = maxi((int)cnt, 1); it->gh = 1;
    for (uint32_t i = 0; i < cnt; i++) it->gx[i] = (uint16_t)i;
  }
  default_scale(it);
}

// OpenRGB 1.1 leaves Razer's ARGB controller in hardware mode, its state after a power cycle, where channels can stay dark or
// frozen on one color (OpenRGB issue 6044). Turns the location OpenRGB reports back into the path of its control interface.
static int razer_argb_path(const char *loc, char path[128]) {
  static const char id[] = "HID: \\\\?\\HID VID_1532&PID_0F1F&MI_00 ";   // the fixed start also keeps a server from naming any other file
  if (_strnicmp(loc, id, sizeof id - 1)) return 0;
  snprintf(path, 128, "%s", loc + 5);
  for (char *c = path; *c; c++) if (*c == ' ') *c = '#';                // rdstr replaced them
  return 1;
}
static void razer_software_mode(const char *loc) {
  char path[128]; if (!razer_argb_path(loc, path)) return;
  HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
  if (h == INVALID_HANDLE_VALUE) return;
  for (int k = 0; k < 5; k++) {   // it drops commands while busy, so repeat until it reports success
    // Razer report: transaction id 0x3F, 2 bytes of data, class 0 command 4 (device mode), mode 3 (software), checksum (xor of those)
    uint8_t r[91] = {[2] = 0x3F, [6] = 2, [8] = 4, [9] = 3, [89] = 5}; DWORD n;
    if (!DeviceIoControl(h, 0xB0191, r, sizeof r, NULL, 0, &n, NULL)) break;        // IOCTL_HID_SET_FEATURE
    Sleep(10); memset(r, 0, sizeof r);
    if (DeviceIoControl(h, 0xB0192, r, sizeof r, r, sizeof r, &n, NULL) && r[1] == 2 && !r[7] && r[8] == 4) break;   // IOCTL_HID_GET_FEATURE
  }
  CloseHandle(h);
}

static int ctrl_slow(uint32_t type, const char *loc) { return type == 1 || type == 2 || !strncmp(loc, "I2C:", 4); }   // DRAM, GPU

// Parses one REQUEST_CONTROLLER_DATA reply, appends its zones as items, and switches the device to Direct mode.
static int parse_ctrl(Net *n, SOCKET s, int idx, const uint8_t *b, uint32_t len, uint32_t proto) {
  Rd r = {b, len, 0, 0}; char name[128], loc[128], tmp[256], zn[128];
  rd32(&r); uint32_t kind = rd32(&r);                   // data_size, device type
  rdstr(&r, name, sizeof name);
  if (proto >= 1) rdstr(&r, tmp, sizeof tmp);           // vendor
  rdstr(&r, tmp, sizeof tmp); rdstr(&r, tmp, sizeof tmp); rdstr(&r, tmp, sizeof tmp);  // description, version, serial
  rdstr(&r, loc, sizeof loc);
  uint16_t nm = rd16(&r); rd32(&r);                     // num_modes, active_mode
  int direct = -1, fallback = -1; uint32_t d0 = 0, d1 = 0, f0 = 0, f1 = 0;
  for (int m = 0; m < nm && !r.bad; m++) {
    uint32_t start = r.i; rdstr(&r, tmp, sizeof tmp);
    skip(&r, 16); if (proto >= 3) skip(&r, 8);          // value flags speed_min speed_max [brightness_min max]
    skip(&r, 12); if (proto >= 3) skip(&r, 4);          // colors_min colors_max speed [brightness]
    skip(&r, 4); uint32_t cmode = rd32(&r);             // direction, color_mode
    skip(&r, 4u * rd16(&r));
    if (!r.bad && direct < 0 && !strcmp(tmp, "Direct")) { direct = m; d0 = start; d1 = r.i; }
    if (!r.bad && fallback < 0 && cmode == 1 && (!strcmp(tmp, "Custom") || !strcmp(tmp, "Static"))) { fallback = m; f0 = start; f1 = r.i; }
  }
  if (direct < 0) { direct = fallback; d0 = f0; d1 = f1; }
  uint16_t nz = rd16(&r); int first = n->nitems, led0 = 0;
  for (int z = 0; z < nz && !r.bad; z++) {
    rdstr(&r, zn, sizeof zn);
    int type = (int)rd32(&r); uint32_t lmin = rd32(&r), lmax = rd32(&r), cnt = rd32(&r);
    uint16_t ml = rd16(&r); uint32_t mh = 0, mw = 0; const uint8_t *map = NULL;
    if (ml) {
      mh = rd32(&r); mw = rd32(&r);
      if (ml < 8 || (uint64_t)mh * mw * 4 != ml - 8u || !need(&r, ml - 8u)) { r.bad = 1; break; }
      map = r.p + r.i; r.i += ml - 8u;
    }
    if (proto >= 4) { uint16_t ns = rd16(&r); for (int k = 0; k < ns && !r.bad; k++) { rdstr(&r, tmp, sizeof tmp); skip(&r, 12); } }
    if (r.bad || cnt > 65535 || led0 + cnt > 65535 || z > 1023) { r.bad = 1; break; }   // bound what a server can claim, before allocating for it
    if (cnt || lmax > lmin) add_item(n, idx, name, loc, zn, nz, z, led0, cnt, lmin, lmax, type, mh, mw, map);
    led0 += (int)cnt;
  }
  uint16_t nl = rd16(&r);
  for (int k = 0; k < nl && !r.bad; k++) { rdstr(&r, tmp, sizeof tmp); skip(&r, 4); }
  int ncol = rd16(&r);
  if (r.bad || led0 != ncol) {                         // malformed: drop this controller's items
    for (int k = first; k < n->nitems; k++) free_item(&n->items[k]);
    n->nitems = first; return 0;
  }
  n->ctrls[idx].slow = ctrl_slow(kind, loc);
  razer_software_mode(loc);
  send_pkt(s, idx, 1100, NULL, 0);                      // SETCUSTOMMODE
  if (direct >= 0) {                                    // UPDATEMODE: 0.9 doesn't apply SETCUSTOMMODE on its own
    uint32_t ml = d1 - d0, ds = 8 + ml; uint8_t *p = malloc(ds);
    if (p) { memcpy(p, &ds, 4); memcpy(p + 4, &direct, 4); memcpy(p + 8, b + d0, ml); send_pkt(s, idx, 1101, p, ds); free(p); }
  }
  return ncol;
}

static void free_net(Net *n) {
  for (int k = 0; k < n->nitems; k++) free_item(&n->items[k]);
  free(n->items); free(n->ctrls); free(n->frame); free(n->prev);
}
static DWORD WINAPI net_thread(LPVOID hwnd) {
  Net *n = calloc(1, sizeof *n);
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_port = htons(PORT); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  DWORD to = 1500; int one = 1; uint32_t len, proto = PROTO, cnt = 0; uint8_t *b;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&to, 4);
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&one, 4);
  if (!n || s == INVALID_SOCKET || connect(s, (struct sockaddr *)&a, sizeof a)) goto fail;
  send_pkt(s, 0, 40, &proto, 4);
  if ((b = recv_pkt(s, 40, &len, &n->again)) && len >= 4) { uint32_t sv; memcpy(&sv, b, 4); n->proto = sv; if (sv < proto) proto = sv; } else proto = 0;
  free(b);
  send_pkt(s, 0, 50, "Canvas LED", 11);
  send_pkt(s, 0, 0, NULL, 0);
  if (!(b = recv_pkt(s, 0, &len, &n->again)) || len < 4) { free(b); goto fail; }
  memcpy(&cnt, b, 4); free(b);
  if (cnt > 256) goto fail;
  n->nctrl = (int)cnt; n->ctrls = calloc(cnt + 1, sizeof(Ctrl));
  if (!n->ctrls) goto fail;
  for (uint32_t i = 0; i < cnt; i++) {
    if (!send_pkt(s, i, 1, &proto, proto ? 4 : 0) || !(b = recv_pkt(s, 1, &len, &n->again))) goto fail;
    n->ctrls[i].n = parse_ctrl(n, s, (int)i, b, len, proto); free(b);
  }
  // Prebuild one buffer holding an UPDATELEDS packet per controller: each frame sends the ones it needs from it.
  for (int i = 0; i < n->nctrl; i++) if (n->ctrls[i].n) { n->ctrls[i].off = n->frame_len; n->frame_len += 22 + 4u * n->ctrls[i].n; }
  n->frame = calloc(n->frame_len + 1, 1); n->prev = calloc(n->frame_len + 1, 1);
  if (!n->frame || !n->prev) goto fail;
  for (int i = 0; i < n->nctrl; i++) if (n->ctrls[i].n) {
    uint8_t *p = n->frame + n->ctrls[i].off; uint32_t ds = 6 + 4u * n->ctrls[i].n, id = 1050, dev = i; uint16_t nc = (uint16_t)n->ctrls[i].n;
    memcpy(p, "ORGB", 4); memcpy(p + 4, &dev, 4); memcpy(p + 8, &id, 4); memcpy(p + 12, &ds, 4); memcpy(p + 16, &ds, 4); memcpy(p + 20, &nc, 2);
  }
  to = 250; setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&to, 4);  // a stalled server must never freeze the UI
  n->s = s;
  if (!PostMessageW(hwnd, WM_NET, 0, (LPARAM)n)) closesocket(s);
  return 0;
fail:
  if (s != INVALID_SOCKET) closesocket(s);
  if (n) { free_net(n); free(n); }
  PostMessageW(hwnd, WM_NET, 0, 0);
  return 0;
}

static void net_close(void) {
  if (G.net.s != INVALID_SOCKET) { closesocket(G.net.s); G.net.s = INVALID_SOCKET; G.full = 1; }
  G.last_try = GetTickCount();
}
static void reconnect_now(void) { net_close(); G.last_try = GetTickCount() - 3000; }

// Split zones that have components (fans/strips on one ARGB channel) into one item per component.
// A channel whose LED count differs from its components is resized in OpenRGB once, then re-enumerated.
static void split_components(void) {
  Net *n = &G.net; Item *out = NULL; int nout = 0, resized = 0;
  for (int k = 0; k < n->nitems; k++) {
    Item it = n->items[k]; char pre[260]; int first = -1, sum = 0, off = 0;
    size_t pl = (size_t)snprintf(pre, sizeof pre, "%s#", it.key);
    for (int s = 0; s < G.nshapes; s++) if (!strncmp(G.shapes[s].key, pre, pl)) { if (first < 0) first = s; sum += G.shapes[s].n; }
    if (first >= 0 && it.lmax > it.lmin && it.n != sum && G.shapes[first].tried < 3 && n->s != INVALID_SOCKET) {
      int32_t v[2] = {it.zone, clampi(sum, it.lmin, it.lmax)};   // capped retries: a server that clamps must not loop us
      G.shapes[first].tried++; resized |= send_pkt(n->s, (uint32_t)it.ctrl, 1000, v, 8);
    }
    for (int s = first < 0 ? G.nshapes : first; s < G.nshapes && off < it.n; s++) {
      Shape *sh = &G.shapes[s]; if (strncmp(sh->key, pre, pl)) continue;
      int c = mini(sh->n, it.n - off); Item *ni = push_item(&out, &nout); if (!ni) break;
      strcpy(ni->key, sh->key); wcscpy(ni->name, sh->name);
      ni->ctrl = it.ctrl; ni->zone = it.zone; ni->led0 = it.led0 + off; ni->n = c; ni->gw = sh->w; ni->gh = sh->h;
      ni->gx = malloc(2 * c + 2); ni->gy = malloc(2 * c + 2); ni->col = calloc(c + 1, 4);
      if (!ni->gx || !ni->gy || !ni->col) { free_item(ni); nout--; break; }
      for (int i = 0; i < c; i++) { ni->gx[i] = sh->xy[2 * i]; ni->gy[i] = sh->xy[2 * i + 1]; }
      default_scale(ni); off += c;
    }
    if (first >= 0 && off >= it.n && (it.n || sum)) { free_item(&it); continue; }
    if (off) {   // LEDs past the last component stay as a plain strip
      it.led0 += off; it.n -= off; it.gw = it.n; it.gh = 1; it.lmin = it.lmax = 0;
      for (int i = 0; i < it.n; i++) { it.gx[i] = (uint16_t)i; it.gy[i] = 0; }
    }
    Item *ni = push_item(&out, &nout); if (ni) *ni = it;
  }
  free(n->items); n->items = out; n->nitems = nout;
  if (resized) { net_close(); G.last_try = GetTickCount() - 2400; }   // OpenRGB applies resizes asynchronously: re-read in ~600 ms
}

static void adopt(Net *n) {
  remember_all();
  if (G.sel >= 0 && G.sel < G.net.nitems) strcpy(G.sel_key, G.net.items[G.sel].key);
  free_net(&G.net); G.net = *n; free(n);
  split_components();
  G.sel = -1; G.drag = 0; if (G.edit != 424) G.edit = 0;   // a name being typed goes on, or its next letters would be shortcuts
  G.blink = NULL; if (G.pick > 2) G.pick = 0;
  float fx_ = 4, fy = 8, rowh = 0;   // flow-place items that have no saved position
  for (int k = 0; k < G.net.nitems; k++) if (find_saved(G.net.items[k].key) >= 0) { fy = CH - 24; break; }
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; int i = find_saved(it->key);
    if (!strcmp(it->key, G.sel_key)) select_only(k);
    if (i >= 0) put_pose(it, &G.saved[i]);
    else {
      float w, h; isize(it, &w, &h);
      if (fx_ + w > CW - 4) { fx_ = 4; fy += rowh + 14; rowh = 0; }
      it->x = fx_; it->y = fy; fx_ += w + 8; rowh = fmaxf(rowh, h);
    }
    clamp_item(it);
  }
  if (G.sel < 0) G.edit = 0;
  G.full = 1;
}
static void resize_zone(Item *it, int delta) {  // ARGB strip length lives in OpenRGB; re-enumerate after
  if (G.net.s == INVALID_SOCKET || it->lmax <= it->lmin) return;
  int32_t v[2] = {it->zone, clampi(it->n + delta, it->lmin, it->lmax)};
  if (v[1] == it->n) return;
  strcpy(G.sel_key, it->key);
  send_pkt(G.net.s, (uint32_t)it->ctrl, 1000, v, 8);
  reconnect_now();
}
static int program_files(wchar_t *p) {  // p: MAX_PATH wide chars
  // Program Files from HKLM (admin-writable only), never %ProgramFiles%: the caller controls our environment and this runs elevated
  DWORD sz = MAX_PATH * sizeof(wchar_t);
  return !RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion", L"ProgramFilesDir", RRF_RT_REG_SZ, NULL, p, &sz);
}
static int own_openrgb(wchar_t *p) { return program_files(p) && wcscat(p, L"\\OpenRGB\\OpenRGB.exe"); }   // where an OpenRGB the user installed lives
// Loopback only: OpenRGB 0.9 listens on every network interface by default, and the server runs elevated with no authentication.
#define SERVER_ARGS L"--server --server-host 127.0.0.1 --noautoconnect"
// 0: no service named OpenRGB (its MSI or our --install adds one); (DWORD)-1: could not ask; else its dwCurrentState. No admin needed.
static DWORD service_state(void) {
  SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), v = m ? OpenServiceW(m, L"OpenRGB", SERVICE_QUERY_STATUS) : NULL;
  SERVICE_STATUS st; DWORD r = !m ? (DWORD)-1 : v ? (QueryServiceStatus(v, &st) ? st.dwCurrentState : (DWORD)-1) : GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST ? 0 : (DWORD)-1;
  if (v) CloseServiceHandle(v);
  if (m) CloseServiceHandle(m);
  return r;
}
enum { LAUNCH_WAIT, LAUNCH_SERVICE, LAUNCH_EXE };
static int launch_how(DWORD state) { return !state ? LAUNCH_EXE : state == SERVICE_STOPPED ? LAUNCH_SERVICE : LAUNCH_WAIT; }   // a starting or running service just needs time
static void launch_openrgb(void) {  // once per session: start the OpenRGB service, else an installed OpenRGB as a headless SDK server
  if (G.launched) return;
  int how = launch_how(service_state());
  if (how == LAUNCH_WAIT) return;   // the next failed connect asks again: never a second copy beside a service that is still scanning
  G.launched = 1;
  wchar_t exe[MAX_PATH + 32];
  if (how == LAUNCH_SERVICE) {   // sc.exe from the system folder, never the search path: it runs elevated
    if (GetSystemDirectoryW(exe, MAX_PATH)) { wcscat(exe, L"\\sc.exe"); ShellExecuteW(G.hwnd, L"runas", exe, L"start OpenRGB", NULL, SW_HIDE); }
    return;
  }
  if (!own_openrgb(exe)) return;
  // elevated: RAM and other SMBus devices are only visible to an admin OpenRGB (one UAC prompt)
  if (GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES) { ShellExecuteW(G.hwnd, L"runas", exe, SERVER_ARGS, NULL, SW_SHOWMINNOACTIVE); return; }
#ifdef BUNDLE  // no OpenRGB of the user's own: rerun ourselves elevated to unpack and start the bundled one (same one UAC prompt)
  if (GetModuleFileNameW(NULL, exe, MAX_PATH) < MAX_PATH) ShellExecuteW(G.hwnd, L"runas", exe, L"--install", NULL, SW_SHOWMINNOACTIVE);
#endif
}
#ifdef BUNDLE
#include <compressapi.h>
#define WSTR_(x) L## #x
#define WSTR(x) WSTR_(x)
// Does this service run from Program Files\Canvas LED\ (dir without its last part, <BUNDLE>)? If not, it is the user's own OpenRGB.
static int our_service(const wchar_t *cmd, const wchar_t *dir) { return !_wcsnicmp(cmd + (*cmd == '"'), dir, wcslen(dir) - wcslen(WSTR(BUNDLE))); }
// Add the OpenRGB service, or point ours at this bundle, and start it. It starts with Windows, so later sign-ins need no UAC prompt.
// No arguments: started as a service, OpenRGB runs its SDK server on 127.0.0.1, with its settings next to its exe where only admins can write.
static int start_service(const wchar_t *dir) {
  wchar_t exe[MAX_PATH + 80] = L"\""; wcscat(exe, dir); wcscat(exe, L"\\OpenRGB.exe\"");   // quoted: the path has spaces
  DWORD rights = SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG | SERVICE_START, n;
  union { QUERY_SERVICE_CONFIGW c; BYTE b[8192]; } q;   // 8 KB is the most it can return
  SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE); if (!m) return 0;
  SC_HANDLE v = CreateServiceW(m, L"OpenRGB", L"OpenRGB", rights, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, exe, NULL, NULL, NULL, NULL, NULL);
  int ours = !!v;
  if (!v && GetLastError() == ERROR_SERVICE_EXISTS && (v = OpenServiceW(m, L"OpenRGB", rights)))
    ours = QueryServiceConfigW(v, &q.c, sizeof q, &n) && our_service(q.c.lpBinaryPathName, dir);
  // All OpenRGB gets of the rights LocalSystem has; if this fails it runs with all of them. The second is only for creating Global file mappings
  // outside session 0, not for its Global mutex on the SMBus: kept to be safe until a run without it is tested on real hardware.
  SERVICE_REQUIRED_PRIVILEGES_INFOW need = {L"SeChangeNotifyPrivilege\0SeCreateGlobalPrivilege\0"};
  if (ours) ChangeServiceConfig2W(v, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &need);
  int ok = v && (!ours || ChangeServiceConfigW(v, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, exe, NULL, NULL, NULL, NULL, NULL, NULL))
    && (StartServiceW(v, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING);
  if (v) CloseServiceHandle(v);
  CloseServiceHandle(m);
  return ok;
}
// Runs elevated (canvas-led.exe --install): unpack the trimmed OpenRGB build.ps1 -Bundle embedded (resource 2) into
// Program Files\Canvas LED\<BUNDLE>, install PawnIO if missing, then run OpenRGB as a service unless the user has their own.
static int install_bundle(void) {
  // like dwmapi below: cabinet.dll is not a KnownDLL, and here a copy planted next to the exe would run as admin
  HMODULE cab = LoadLibraryExW(L"cabinet.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); if (!cab) return 1;
  typeof(&CreateDecompressor) create = (void *)GetProcAddress(cab, "CreateDecompressor");
  typeof(&Decompress) unpack = (void *)GetProcAddress(cab, "Decompress");
  typeof(&CloseDecompressor) done = (void *)GetProcAddress(cab, "CloseDecompressor");
  wchar_t dir[MAX_PATH + 64], path[MAX_PATH + 200];
  if (!program_files(dir)) return 1;
  wcscat(dir, L"\\Canvas LED"); CreateDirectoryW(dir, NULL);
  wcscat(dir, L"\\" WSTR(BUNDLE)); CreateDirectoryW(dir, NULL);
  wcscpy(path, dir); wcscat(path, L"\\OpenRGB.exe");
  if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {  // OpenRGB.exe is packed last, so it existing means a finished unpack
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(2), MAKEINTRESOURCEW(10));  // 10 = RT_RCDATA
    void *src = r ? LockResource(LoadResource(NULL, r)) : NULL;
    DWORD srcn = r ? SizeofResource(NULL, r) : 0;
    DECOMPRESSOR_HANDLE h; SIZE_T n = 0;
    if (!src || !create || !unpack || !done || !create(COMPRESS_ALGORITHM_LZMS, NULL, &h)) return 1;
    unpack(h, src, srcn, NULL, 0, &n);  // asks for the unpacked size
    uint8_t *buf = n ? malloc(n) : NULL;
    int ok = buf && unpack(h, src, srcn, buf, n, &n);
    done(h);
    for (uint8_t *p = buf, *end = buf + n; ok && p < end;) {  // per file: u16 name length, UTF-16 name, u32 size, bytes
      uint16_t nl; uint32_t sz; DWORD wr = 0;
      if (end - p < 2 || (memcpy(&nl, p, 2), nl > 64) || end - p < 6 + 2 * nl) { ok = 0; break; }
      wchar_t *e = path + wcslen(dir); *e++ = L'\\';
      memcpy(e, p + 2, 2u * nl); e[nl] = 0; p += 2 + 2 * nl;
      memcpy(&sz, p, 4); p += 4;
      if ((size_t)(end - p) < sz) { ok = 0; break; }
      HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      ok = f != INVALID_HANDLE_VALUE && WriteFile(f, p, sz, &wr, NULL) && wr == sz;
      if (f != INVALID_HANDLE_VALUE) { CloseHandle(f); if (!ok) DeleteFileW(path); }   // a cut-off OpenRGB.exe must not pass for a finished unpack
      p += sz;
    }
    free(buf);
    if (!ok) return 1;
  }
  HKEY k;  // PawnIO is a kernel driver: present once its service key exists
  if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\PawnIO", 0, KEY_READ, &k)) RegCloseKey(k);
  else {
    wcscpy(path, dir); wcscat(path, L"\\PawnIO_setup.exe");
    SHELLEXECUTEINFOW se = {sizeof se, SEE_MASK_NOCLOSEPROCESS, NULL, L"open", path, L"-install -silent", dir, SW_HIDE};
    if (ShellExecuteExW(&se) && se.hProcess) { WaitForSingleObject(se.hProcess, 120000); CloseHandle(se.hProcess); }
  }
  // setup.ps1 may have come here only for PawnIO: our service would start beside the user's own OpenRGB at every boot
  if (!service_state() && own_openrgb(path) && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return 0;
  return !start_service(dir);
}
#endif

SMALL_END

static int ctrl_due(Ctrl *c, double ms) {   // may it get a frame now? counts as sent if so
  if (!c->slow) return 1;
  if (ms < c->next - 4) return 0;   // frames jitter: at 30 fps an exact check would refuse one that is a hair early, and double that interval
  const double gap = 1000.0 / SLOW_FPS; c->next = (ms - c->next > gap ? ms : c->next) + gap;   // a fixed schedule, so the average holds at any frame rate
  return 1;
}

// The server talks unprompted for DEVICE_LIST_UPDATED (id 100): re-enumerate. Other packets (OpenRGB 1.1 sends one when a profile is saved) are dropped.
// Reads only what FIONREAD said is waiting, so it never blocks; a header that is only partly there stays for the next tick.
static void net_events(Net *n, u_long avail) {
  uint8_t b[256]; uint32_t h[4];
  while (avail) {
    if (n->skip) {
      u_long want = n->skip < avail ? n->skip : avail; int k = recv(n->s, (char *)b, (int)(want < sizeof b ? want : sizeof b), 0);
      if (k <= 0) { net_close(); return; }
      n->skip -= k; avail -= k; continue;
    }
    if (avail < 16) return;
    if (recv(n->s, (char *)h, 16, 0) != 16 || memcmp(h, "ORGB", 4) || h[3] > (16u << 20)) { net_close(); return; }
    avail -= 16;
    if (h[2] == 100) { reconnect_now(); return; }
    n->skip = h[3];
  }
}
// Evaluate the effect at every LED and write the frame; send OpenRGB the controllers that changed, and all of them once a second.
static void tick_leds(void) {
  Net *n = &G.net;
  DWORD step = (GetTickCount() - G.blink_at) / 200;   // 5 flashes: 200 ms on, 200 ms off
  if (step >= 10) G.blink = NULL;
  for (int k = 0; k < n->nitems; k++) {
    Item *it = &n->items[k];
    uint8_t *p = n->frame ? n->frame + n->ctrls[it->ctrl].off + 22 + 4u * it->led0 : NULL;
    for (int i = 0; i < it->n; i++) {
      float x, y; led_pos(it, i, &x, &y);
      uint32_t c = G.blink ? (it == G.blink && step % 2 == 0 ? 0x0000ff : 0) : it->hidden ? 0 : it->own & OWN ? it->own & 0xffffff : dim(fx(G.effect, clampf(x / CW, 0, 1), clampf(y / CH, 0, 1), (float)*clk()), cur()->bright);
      it->col[i] = c;
      if (p) { p[4 * i] = c >> 16; p[4 * i + 1] = c >> 8 & 255; p[4 * i + 2] = c & 255; p[4 * i + 3] = 0; }
    }
  }
  if (n->s == INVALID_SOCKET) return;   // with no controllers too: OpenRGB answers before its device scan, then reports what it finds
  u_long avail = 0;
  if (!ioctlsocket(n->s, FIONREAD, &avail) && avail) { net_events(n, avail); if (n->s == INVALID_SOCKET) return; }
  double ms = G.last.QuadPart * 1000.0 / G.qpf.QuadPart; int all = ms - G.last_send > 1000;
  WSABUF b[256]; DWORD nb = 0, len = 0, sent;   // net_thread takes no more controllers than this
  for (int k = 0; k < n->nctrl; k++) {
    Ctrl *c = &n->ctrls[k]; uint8_t *p = n->frame + c->off, *was = n->prev + c->off; uint32_t l = 22 + 4u * c->n;
    if (!c->n || (!all && (!memcmp(p, was, l) || !ctrl_due(c, ms)))) continue;   // not due: still differs from prev, so its last color goes out later
    memcpy(was, p, l); b[nb++] = (WSABUF){l, (char *)p}; len += l;
  }
  if (all) G.last_send = ms;
  if (nb && (WSASend(n->s, b, nb, &sent, 0, NULL, NULL) || sent != len)) net_close();   // one call, so a frame is never left half sent on a live connection
}

// ---------------------------------------------------------------- pixel drawing
static void blend(int x, int y, int w, int h, uint32_t c, int a) {  // a: 0..256
  int x0 = maxi(x, CLIP.left), y0 = maxi(y, CLIP.top), x1 = mini(x + w, CLIP.right), y1 = mini(y + h, CLIP.bottom);
  for (int j = y0; j < y1; j++) {
    uint32_t *r = P + j * PW;
    if (a >= 256) for (int i = x0; i < x1; i++) r[i] = c;
    else for (int i = x0; i < x1; i++) r[i] = lerp8(c, r[i], (uint32_t)a);
  }
}
static void fill(int x, int y, int w, int h, uint32_t c) { blend(x, y, w, h, c, 256); }
// Rounded rect with antialiased corners, at opacity a (0..256): filled when t is 0, else an outline t px thick.
static void rshape(int x, int y, int w, int h, int r, int t, uint32_t c, int a) {
  r = mini(r, mini(w, h) / 2);
  if (t) {
    int k = maxi(r, t);
    blend(x + r, y, w - 2 * r, t, c, a); blend(x + r, y + h - t, w - 2 * r, t, c, a);
    blend(x, y + k, t, h - 2 * k, c, a); blend(x + w - t, y + k, t, h - 2 * k, c, a);
  } else { blend(x + r, y, w - 2 * r, r, c, a); blend(x, y + r, w, h - 2 * r, c, a); blend(x + r, y + h - r, w - 2 * r, r, c, a); }
  for (int j = 0; j < r; j++) for (int i = 0; i < r; i++) {
    float dx = r - i - .5f, dy = r - j - .5f, d = sqrtf(dx * dx + dy * dy), k = clampf(r - d + .5f, 0, 1);
    if (t) k -= clampf(r - t - d + .5f, 0, 1);
    int e = (int)(k * a); if (e <= 0) continue;
    blend(x + i, y + j, 1, 1, c, e); blend(x + w - 1 - i, y + j, 1, 1, c, e);
    blend(x + i, y + h - 1 - j, 1, 1, c, e); blend(x + w - 1 - i, y + h - 1 - j, 1, 1, c, e);
  }
}
static void rrect(int x, int y, int w, int h, int r, uint32_t c) { rshape(x, y, w, h, r, 0, c, 256); }
static void disc(int cx, int cy, int d, uint32_t c) { rrect(cx - d / 2, cy - d / 2, d, d, d / 2, c); }
static void round_corners(RECT c, int r, uint32_t bg) {  // fade what lies outside rounded corners back to bg
  for (int j = 0; j < r; j++) for (int i = 0; i < r; i++) {
    float dx = r - i - .5f, dy = r - j - .5f, out = clampf(sqrtf(dx * dx + dy * dy) - r + .5f, 0, 1);
    if (out <= 0) continue;
    int xs[2] = {c.left + i, c.right - 1 - i}, ys[2] = {c.top + j, c.bottom - 1 - j};
    for (int q = 0; q < 4; q++) blend(xs[q & 1], ys[q >> 1], 1, 1, bg, (int)(out * 256));
  }
}
// Darkens the preview behind a device. The pixel's unused top byte marks what is already dark, so where devices
// overlap the shade stays even instead of stacking. (The preview repaints first each frame, which clears the marks.)
static void shade(RECT q, int r) {
  int h = q.bottom - q.top, y1 = mini(q.bottom, G.canvas.bottom);
  for (int y = q.top; y < y1; y++) {
    int j = mini(y - q.top, h - 1 - (y - q.top)); float dy = r - j - .5f, in = j < r ? r - sqrtf(fmaxf(0, r * r - dy * dy)) : 0;
    int a = q.left + (int)in, b = q.right - 1 - (int)in, edge = (int)((1.f - (in - (int)in)) * 176); uint32_t *row = P + y * PW;
    for (int x = a; x <= b && x < G.canvas.right; x++) {
      if (row[x] >> 24) continue;
      int rim = x == a || x == b;
      row[x] = lerp8(0x060606, row[x], rim ? edge : 176) | (rim ? 0 : 1u << 24);
    }
  }
}
static inline uint32_t addc(uint32_t d, uint32_t c, uint32_t g) {  // d + c * g/256 per channel, saturating
  uint32_t r = (d >> 16 & 255) + ((c >> 16 & 255) * g >> 8), gg = (d >> 8 & 255) + ((c >> 8 & 255) * g >> 8), b = (d & 255) + ((c & 255) * g >> 8);
  return RGB3(r > 255 ? 255 : r, gg > 255 ? 255 : gg, b > 255 ? 255 : b);
}
static void glow_row(uint32_t *d, const uint8_t *g, int n, uint32_t c) {   // addc over a row, four pixels at a time
  __m128i z = _mm_setzero_si128(), k = _mm_unpacklo_epi8(_mm_set1_epi32((int)c), z); int i = 0, v;
  for (; i + 4 <= n; i += 4) {
    memcpy(&v, g + i, 4); if (!v) continue;
    __m128i m = _mm_cvtsi32_si128(v); m = _mm_unpacklo_epi8(m, m); m = _mm_unpacklo_epi8(m, m);   // each coverage byte to all four channels
    __m128i lo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(m, z), k), 8), hi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(m, z), k), 8);
    _mm_storeu_si128((void *)(d + i), _mm_adds_epu8(_mm_loadu_si128((void *)(d + i)), _mm_packus_epi16(lo, hi)));
  }
  for (; i < n; i++) d[i] = addc(d[i], c, g[i]);
}
// A round LED of diameter d: its soft additive halo (glow), or the antialiased disc itself. Masks are built once per diameter.
#define LED_MAX 64
static struct { int m; uint8_t *core, *glow; } MK[LED_MAX + 1];
static void led(int cx, int cy, int d, uint32_t c, int glow) {
  d = mini(d, LED_MAX);
  if (d < 4) { if (!glow) fill(cx - d / 2, cy - d / 2, d, d, c); return; }
  int R = (int)ceilf(d * 1.2f), m = 2 * R + 1; float rc = d / 2.f;
  if (!MK[d].core) {
    uint8_t *b = malloc(2u * m * m); if (!b) return;
    for (int y = 0; y < m; y++) for (int x = 0; x < m; x++) {
      float r = hypotf(x - R, y - R), g = clampf(1.f - (r - rc) / (R + .5f - rc), 0, 1);
      b[y * m + x] = (uint8_t)(clampf(rc - r + .5f, 0, 1) * 255.f);
      b[m * m + y * m + x] = (uint8_t)(g * g * 80.f);
    }
    MK[d].m = m; MK[d].core = b; MK[d].glow = b + m * m;
  }
  RECT k = G.canvas; int e = glow ? R : d / 2 + 1;   // halos stay on the canvas
  int x0 = maxi(cx - e, k.left), y0 = maxi(cy - e, k.top), x1 = mini(cx + e + 1, k.right), y1 = mini(cy + e + 1, k.bottom);
  for (int y = y0; y < y1; y++) {
    uint32_t *row = P + y * PW; const uint8_t *q = (glow ? MK[d].glow : MK[d].core) + (y - cy + R) * m - cx + R;
    if (glow) glow_row(row + x0, q + x0, x1 - x0, c);
    else for (int x = x0; x < x1; x++) if (q[x]) row[x] = lerp8(c, row[x], q[x] + (q[x] >> 7));
  }
}
SMALL_BEGIN
static void txt(HFONT f, uint32_t c, int x, int y, int w, int h, const wchar_t *s, UINT fl) {
  SelectObject(G.mdc, f); SetTextColor(G.mdc, cref(c));
  RECT r = {x, y, x + w, y + h}; DrawTextW(G.mdc, s, -1, &r, fl | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
  GdiFlush();   // so text and direct pixel writes can be mixed in any order
}
static void clip(RECT r) { CLIP = r; SelectClipRgn(G.mdc, NULL); IntersectClipRect(G.mdc, r.left, r.top, r.right, r.bottom); }
static int rw(RECT r) { return r.right - r.left; }
static int rh(RECT r) { return r.bottom - r.top; }
static void txtr(HFONT f, uint32_t c, RECT r, const wchar_t *s, UINT fl) { txt(f, c, r.left, r.top, rw(r), rh(r), s, fl); }
static int text_w(HFONT f, const wchar_t *s) { SIZE z = {0}; SelectObject(G.mdc, f); GetTextExtentPoint32W(G.mdc, s, (int)wcslen(s), &z); return z.cx; }

// ---------------------------------------------------------------- layout & painting
static int resizable(void) { return nsel() == 1 && G.net.items[G.sel].lmax > G.net.items[G.sel].lmin; }
static void four(RECT *r, int x, int w, int y, int h) {   // four equal boxes side by side
  int g = S(6);
  for (int i = 0; i < 4; i++) SetRect(&r[i], x + i * (w + g) / 4, y, x + (i + 1) * (w + g) / 4 - g, y + h);
}
static int panel_w(int w) { return clampi(w, S(312), G.W - S(548)); }   // from what its rows need to what the canvas can spare: the smallest window has room for the narrowest only
static void layout(void) {
  int W = G.W, H = G.H, m = S(20), head = S(46), foot = S(54);
  SetRect(&G.panel, W - S(16) - panel_w(S(G.side)), S(4), W - S(16), H - S(12));
  SetRect(&G.grip, G.panel.left - S(12), G.panel.top, G.panel.left, G.panel.bottom);
  // left side, as one block from the top: status row, canvas, bar with the hints and the snap switch
  int aw = maxi(G.panel.left - 2 * m, 16), ah = maxi(H - S(16) - head - foot, 10), cw = aw, ch = (int)(aw * CH / CW);
  if (ch > ah) { ch = ah; cw = (int)(ah * CW / CH); }
  int cx = m + (aw - cw) / 2, cy = S(4) + head;
  SetRect(&G.canvas, cx, cy, cx + cw, cy + ch);
  SetRect(&G.top, cx, S(4), cx + cw, cy - S(10));
  SetRect(&G.info, cx, G.canvas.bottom + S(10), cx + cw, G.canvas.bottom + foot);
  SetRect(&G.snapr, G.info.right - S(150), G.info.top, G.info.right - S(16), G.info.bottom);
  SetRect(&G.asbtn, G.top.right - (G.file[0] ? S(104) : 0), G.top.top, G.top.right, G.top.bottom);   // Save as: only once Save has a file of its own
  int sr = G.file[0] ? G.asbtn.left - S(8) : G.top.right;
  SetRect(&G.savebtn, sr - S(80), G.top.top, sr, G.top.bottom);
  SetRect(&G.loadbtn, G.savebtn.left - S(88), G.top.top, G.savebtn.left - S(8), G.top.bottom);
  // properties of the selection, at the bottom of the panel: with none they fall below the window, out of reach
  int x = G.panel.left + S(16), w = rw(G.panel) - S(32), c = x + S(86), ns = nsel(), y;   // c: where controls start, right of their label
  int dh = ns ? S(148) + (ns == 1) * S(68) + resizable() * S(34) : 0;
  SetRect(&G.dock, G.panel.left, G.panel.bottom - dh, G.panel.right, G.panel.bottom);
  SetRect(&G.view, G.panel.left, G.panel.top, G.panel.right, G.dock.top - (ns ? S(8) : 0));
  if (!ns) y = H; else y = G.dock.top;
  SetRect(&G.namer, x - S(8), y + S(9), x + w - S(28), y + (ns == 1 ? S(33) : 0));   // empty with several selected
  SetRect(&G.dockx, x + w - S(22), y + S(12), x + w + S(6), y + S(40));
  four(G.fld, x, w, y + S(60), S(32)); y += S(102);
  if (ns == 1) {
    four(G.rotr, c, x + w - c, y + S(4), S(26)); y += S(34);
    SetRect(&G.colbtn, c, y + S(5), c + S(44), y + S(29)); SetRect(&G.folr, c + S(60), y, x + w, y + S(34)); y += S(34);
  }
  if (resizable()) { SetRect(&G.minus, c, y + S(4), c + S(36), y + S(30)); SetRect(&G.plus, x + w - S(36), y + S(4), x + w, y + S(30)); y += S(34); }
  SetRect(&G.visr, x, y, x + w, y + S(34));
  // the cards: a folded one lays its contents out far above the window, where nothing draws or hits them
  #define CARD(i) int y##i = G.closed >> i & 1 ? -S(9999) : y + S(44), t##i = y; { int y = y##i;
  #define CARD_END(i) y##i = y; } y = G.closed >> i & 1 ? t##i + S(44) : y##i + S(10); SetRect(&G.sec[i], G.panel.left, t##i, G.panel.right, y); y += S(8);
  y = G.panel.top - G.scroll;
  CARD(0)
    for (int i = 0; i < NFX; i += 4) { RECT q[4]; four(q, x, w, y + i / 4 * S(66), S(60)); memcpy(&G.fxr[i], q, sizeof(RECT) * mini(4, NFX - i)); }
    y += (NFX + 3) / 4 * S(66);
  CARD_END(0)
  CARD(1)
    four(G.slotr, c, x + w - c, y + S(2), S(26)); y += S(34);
    SetRect(&G.colr, x, y, x + w, y + S(34)); y += S(34);
    SetRect(&G.sw2, x + w - S(44), G.colr.top + S(5), x + w, G.colr.bottom - S(5));
    SetRect(&G.sw1, G.sw2.left - S(52), G.sw2.top, G.sw2.left - S(8), G.sw2.bottom);
    SetRect(&G.rbw, x, y, x + w, y + S(32)); y += S(34);
    // the settings only some effects have come last, so the others never move
    int e = G.effect, pt = e == RIPPLE || e == SPIN, has[8] = {1, 1, 1, !!FX_SIZE[e].label, !!FX_FADE[e].label, FX_ANGLE[e], pt, pt};
    RECT *sl[8] = {&G.spd, &G.brt, &G.fpsr, &G.sizer, &G.fader, &G.angr, &G.pxr, &G.pyr};
    for (int i = 0; i < 8; i++) { SetRectEmpty(sl[i]); if (has[i]) { SetRect(sl[i], c, y + S(6), x + w - S(58), y + S(24)); y += S(30); } }
    SetRectEmpty(&G.flipr); if (FX_FLIP[e]) { SetRect(&G.flipr, x, y, x + w, y + S(32)); y += S(32); }
  CARD_END(1)
  CARD(2)
    G.row_h = S(32); SetRect(&G.list, x - S(8), y, x + w + S(8), y + G.net.nitems * G.row_h); y = G.list.bottom;
  CARD_END(2)
  G.total = y - S(8) - G.panel.top + G.scroll;
  int lim = maxi(G.total - rh(G.view), 0); if (G.scroll > lim) { G.scroll = lim; layout(); return; }
  // color picker popover: under the swatches, lifted to stay on screen, or above the properties for a device's own color
  int pw = w + S(16), ph = S(12 + 120 + 12 + 14 + 14 + 24 + 10 + 20 + 10);
  int px = x - S(8), py = G.pick > 2 ? G.colbtn.top - S(10) - ph : mini(G.sw1.bottom + S(10), H - ph - S(10));
  SetRect(&G.pop, px, py, px + pw, py + ph);
  int ix = G.pop.left + S(12), iw = rw(G.pop) - S(24), sw = (iw - 7 * S(8)) / 8;
  SetRect(&G.svr, ix, py + S(12), ix + iw, py + S(132));
  SetRect(&G.hur, ix, G.svr.bottom + S(12), ix + iw, G.svr.bottom + S(26));
  for (int i = 0; i < 8; i++) SetRect(&G.pre[i], ix + i * (sw + S(8)), G.hur.bottom + S(14), ix + i * (sw + S(8)) + sw, G.hur.bottom + S(38));
  SetRect(&G.hexr, ix, G.pre[0].bottom + S(10), ix + iw, G.pre[0].bottom + S(30));
  G.full = 1;
}
static void reveal(int k) {   // scrolls row k of the device list into view
  layout(); if (G.closed >> DEVS & 1) return;
  int y = G.list.top + k * G.row_h;
  G.scroll += y < G.view.top ? y - G.view.top : maxi(y + G.row_h - G.view.bottom, 0);
}
static int uses_color(int i) { return i < (G.effect == WAVE && cur()->flip ? 2 : FX_COLORS[G.effect]); }   // does the effect use color i (0 or 1)?
static RECT swatch1(void) { return uses_color(1) ? G.sw1 : G.sw2; }   // color 1 takes the right edge when it is alone
static RECT handle_px(RECT r) {  // grab area of the resize corner; never more than the item's bottom-right quarter
  return (RECT){maxi(r.left + rw(r) / 2, r.right - S(12)), maxi(r.top + rh(r) / 2, r.bottom - S(12)), r.right + S(6), r.bottom + S(6)};
}

// Name tags. The text is rendered once into an 8-bit mask, so every frame can blend it over the live canvas without GDI.
static void label_mask(Item *it) {   // draws in the top-left of the back buffer: only call before a full repaint
  const wchar_t *s = item_name(it); int w = mini(text_w(G.f_small, s), S(200)), h = S(20);
  fill(0, 0, w, h, 0); txt(G.f_small, 0xffffff, 0, 0, w, h, s, DT_END_ELLIPSIS);
  it->lw = it->lh = 0;
  if (!(it->lm = malloc((size_t)w * h + 1))) return;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) it->lm[y * w + x] = (uint8_t)P[y * PW + x];
  it->lw = w; it->lh = h;
}
static int tag_blocked(const RECT *l, int k) {   // would item k's tag cover another device, or a tag placed before it?
  RECT o;
  for (int q = 0; q < G.net.nitems; q++) {
    Item *it = &G.net.items[q]; if (q == k || it->hidden) continue;
    RECT r = item_px(it); if (IntersectRect(&o, l, &r) || (q < k && it->shown && IntersectRect(&o, l, &it->lr))) return 1;
  }
  return 0;
}
// Puts each tag in the first free spot around its device. With no free spot the tag shows only while its device is
// hovered or selected (shown = 0).
static void place_labels(void) {
  RECT c = G.canvas; int g = S(4); InflateRect(&c, -g, -g);
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; RECT r = item_px(it); int w = it->lw + S(16), h = it->lh, my = (r.top + r.bottom - h) / 2;
    POINT at[6] = {{r.left, r.top - h - g}, {r.left, r.bottom + g}, {r.right - w, r.top - h - g}, {r.right - w, r.bottom + g}, {r.right + g, my}, {r.left - w - g, my}};
    it->shown = 0;
    for (int i = 0; i < 6 && !it->shown && !it->hidden; i++) {
      RECT l = {at[i].x, at[i].y, at[i].x + w, at[i].y + h};
      if (l.left >= c.left && l.top >= c.top && l.right <= c.right && l.bottom <= c.bottom && !tag_blocked(&l, k)) { it->lr = l; it->shown = 1; }
    }
    if (!it->shown) {   // for hover and selection: above the device, or below when there is no room
      int lx = maxi(c.left, mini(r.left, c.right - w)), ly = at[0].y >= c.top ? at[0].y : mini(at[1].y, c.bottom - h);
      SetRect(&it->lr, lx, ly, lx + w, ly + h);
    }
  }
}
static void paint_label(const Item *it, int sel) {
  RECT l = it->lr; uint32_t c = sel ? 0x111111 : C_TEXT;
  rshape(l.left, l.top, rw(l), rh(l), rh(l) / 2, 0, sel ? 0xffffff : 0x0c0c0c, sel ? 256 : 150);
  for (int y = 0; y < it->lh; y++) {
    uint32_t *row = P + (l.top + y) * PW + l.left + S(8); const uint8_t *m = it->lm + y * it->lw;
    for (int x = 0; x < it->lw; x++) if (m[x]) row[x] = lerp8(c, row[x], m[x] + (m[x] >> 7));
  }
}
static int hot_item(void) {   // hovered on the canvas or in the device list
  int k = G.hover >= 2000 ? G.hover - 2000 : G.hover >= 1000 ? G.hover - 1000 : -1;
  return k < G.net.nitems ? k : -1;
}

SMALL_END
// Painted in layers (shade, outlines, halos, LEDs, tags, selection), never device by device, so an overlapping
// device cannot dim or cut up another one.
static void paint_canvas(void) {
  RECT c = G.canvas; int cw = rw(c), ch = rh(c), n = G.net.nitems, hot = hot_item(); float ppu = cw / CW, t = (float)*clk(), k = cur()->bright * 0.28f;
  // Preview: the same effect function sampled every 4 px, lerped across, rows copied down; dimmed so LEDs stand out.
  // Effects that do not vary down the canvas compute one row and copy it.
  int e = G.effect, flat = e == SOLID || e == BREATHE || e == CYCLE || ((e == COMET || e == OCEAN || e == SWEEP) && cur()->ang % 180 == 0), step = flat ? ch : 4;
  for (int y = 0; y < ch; y += step) {
    float v = (y + 2.f) / ch; uint32_t *r0 = P + (c.top + y) * PW + c.left, a = dim(fx(e, 0, v, t), k);
    for (int x = 0; x < cw; x += 4) {
      uint32_t b = dim(fx(e, fminf((x + 4.f) / cw, 1.f), v, t), k);
      for (int i = 0; i < 4 && x + i < cw; i++) r0[x + i] = lerp8(a, b, 256 - 64 * i);
      a = b;
    }
    for (int j = 1; j < step && y + j < ch; j++) memcpy(r0 + j * PW, r0, cw * 4u);
  }
  int dot = maxi(S(1.5f), 1), g = G.snap ? 5 * GRID : 20;
  for (int j = g; j < CH; j += g) for (int i = g; i < CW; i += g) blend(c.left + (int)(i * ppu) - dot / 2, c.top + (int)(j * ppu) - dot / 2, dot, dot, 0xffffff, 48);
  // The selected devices' LEDs go on top with a dark rim: lights at one spot always share a color, so they would merge.
  for (int pass = 0; pass < 6; pass++) for (int q = 0; q < n; q++) {
    Item *it = &G.net.items[q]; if (it->hidden || (pass >= 3 && (pass > 3) != it->on)) continue;
    RECT r = item_px(it); int rad = mini(S(8), mini(rw(r), rh(r)) / 2);
    if (pass == 0) shade(r, rad);
    else if (pass == 1) rshape(r.left, r.top, rw(r), rh(r), rad, S(1), 0xffffff, q == hot ? 150 : 44);
    else for (int i = 0, d = maxi(2, (int)(fminf(it->sx, it->sy) * ppu * 0.62f)); i < it->n; i++) {
      float x, y; led_pos(it, i, &x, &y);
      led(c.left + (int)(x * ppu), c.top + (int)(y * ppu), pass == 4 ? d + 2 * S(1) : d, pass == 4 ? 0x0a0a0a : it->col[i], pass == 2);
    }
  }
  for (int q = 0; q < n; q++) if (G.net.items[q].shown && !G.net.items[q].on && q != hot) paint_label(&G.net.items[q], 0);
  if (hot >= 0 && !G.net.items[hot].on && !G.net.items[hot].hidden) paint_label(&G.net.items[hot], 0);
  float bx, by, bw, bh; int ns = sel_box(&bx, &by, &bw, &bh);
  EACH_SEL(it) if (!it->hidden) {
    RECT r = item_px(it); int rad = mini(S(8), mini(rw(r), rh(r)) / 2) + S(2);
    InflateRect(&r, S(2), S(2));   // around the device, not over its LEDs
    rshape(r.left, r.top, rw(r), rh(r), rad, S(2), 0xffffff, 256);
  }
  if (ns) {
    RECT r = box_px(bx, by, bw, bh); InflateRect(&r, S(2), S(2));
    if (ns > 1) rshape(r.left, r.top, rw(r), rh(r), 0, S(1), 0xffffff, 150);
    disc(r.right - S(3), r.bottom - S(3), S(14), 0x111111); disc(r.right - S(3), r.bottom - S(3), S(10), 0xffffff);   // resize handle
  }
  EACH_SEL(it) if (!it->hidden && (ns == 1 || it->shown)) paint_label(it, 1);
  if (G.drag == 3 && !IsRectEmpty(&G.box)) {
    rshape(G.box.left, G.box.top, rw(G.box), rh(G.box), 0, 0, 0xffffff, 40); rshape(G.box.left, G.box.top, rw(G.box), rh(G.box), 0, S(1), 0xffffff, 256);
  }
  if (G.slider == 204 || G.slider == 205 || G.hover == 204 || G.hover == 205) {   // where the effect radiates from, while it is being set
    int x = c.left + (int)(cur()->px * cw), y = c.top + (int)(cur()->py * ch);
    disc(x, y, S(18), 0x111111); disc(x, y, S(14), 0xffffff);
  }
  round_corners(c, S(12), C_BG); rshape(c.left, c.top, cw, ch, S(12), S(1), 0xffffff, 26);
  if (!n)
    txtr(G.f_ui, C_TEXT, c, G.connecting || G.net.s != INVALID_SOCKET ? L"Looking for devices\x2026" : L"No devices yet. Start OpenRGB with its SDK server on (port 6742).", DT_CENTER);
}

SMALL_BEGIN
static void slider(RECT r, float k, int id) {
  int cy = (r.top + r.bottom) / 2 + S(1), w = rw(r), kx = r.left + (int)(w * k), hot = G.hover == id || G.slider == id;
  rrect(r.left, cy - S(2), w, S(4), S(2), C_LINE);
  rrect(r.left, cy - S(2), maxi(kx - r.left, S(4)), S(4), S(2), hot ? 0xffffff : 0xc8c8c8);
  disc(kx, cy, S(hot ? 16 : 14), 0xffffff);
}
static void button(RECT r, int id, const wchar_t *icon, const wchar_t *label) {
  int tw = label ? text_w(G.f_ui, label) : 0, iw = S(16), x = r.left + (rw(r) - iw - (label ? S(8) + tw : 0)) / 2;
  rrect(r.left, r.top, rw(r), rh(r), S(8), G.hover == id ? C_HOT : C_RAISE);
  txt(G.f_icon, C_TEXT, x, r.top, iw, rh(r), icon, DT_CENTER | DT_NOCLIP);
  if (label) txt(G.f_ui, C_TEXT, x + iw + S(8), r.top, tw, rh(r), label, DT_NOCLIP);
}
static void card(RECT r, int edge) { rrect(r.left, r.top, rw(r), rh(r), S(12), C_PANEL); rshape(r.left, r.top, rw(r), rh(r), S(12), S(1), 0xffffff, edge); }
static void choice(RECT r, int on, int id, const wchar_t *label) {   // one of four
  rrect(r.left, r.top, rw(r), rh(r), S(6), on ? 0xffffff : G.hover == id ? C_HOT : C_RAISE);
  txtr(G.f_small, on ? 0x111111 : C_TEXT, r, label, DT_CENTER);
}
static void swatch(RECT r, uint32_t c, int rainbow, int open, int id) {
  for (int x = 0; x < rw(r); x++) fill(r.left + x, r.top, 1, rh(r), rainbow ? hue((float)x / rw(r)) : c);
  round_corners(r, S(6), C_PANEL);
  rshape(r.left, r.top, rw(r), rh(r), S(6), S(open ? 2 : 1), 0xffffff, open ? 256 : G.hover == id ? 150 : 44);
}
static void setting(RECT r, float k, int id, const wchar_t *label, const wchar_t *value) {   // label, slider r, value
  int x = G.panel.left + S(16), w = rw(G.panel) - S(32);
  txt(G.f_ui, C_TEXT, x, r.top, w, rh(r), label, 0); txt(G.f_ui, C_DIM, x, r.top, w, rh(r), value, DT_RIGHT);
  slider(r, k, id);
}
static void toggle(RECT r, int on, int enabled, int id, const wchar_t *label) {   // label, switch
  int x = r.right - S(36), y = (r.top + r.bottom) / 2 - S(10); on = on && enabled;
  txtr(G.f_ui, enabled ? C_TEXT : C_OFF, r, label, 0);
  rrect(x, y, S(36), S(20), S(10), on ? 0xffffff : G.hover == id ? 0x4a4a4a : C_LINE);
  disc(x + S(on ? 26 : 10), y + S(10), S(12), on ? 0x111111 : enabled ? 0xc8c8c8 : C_OFF);
}
static uint32_t thumb(int i, float u, float v) {   // a still of effect i; what changes over time is laid out left to right
  switch (i) {
  case 0: return look(i)->c1;
  case 1: return hue(u * 0.8f + v * 0.4f);
  case 2: return mix(look(i)->c1, look(i)->c2, clampf((0.5f - u) / 0.08f + 0.5f, 0, 1));
  case 3: return mix(look(i)->c1, look(i)->c2, 0.5f - 0.5f * cosf(u * 6.2832f));
  case CYCLE: return hue(floorf(u * 5) / 5);
  default: return fx(i, u, v, 2.3f);
  }
}
static const uint32_t *tile(int i, int w, int h) {   // thumb(i) as pixels, kept until a setting of the effect changes: hovering must not recompute them all
  static struct { uint32_t *px; int w, h; Look l; } T[NFX]; typeof(T[0]) *t = &T[i];
  if (t->px && t->w == w && t->h == h && !memcmp(&t->l, look(i), sizeof t->l)) return t->px;
  uint32_t *px = realloc(t->px, (size_t)w * h * 4 + 4); if (!px) return NULL;
  t->px = px; t->w = w; t->h = h; t->l = *look(i);
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) *px++ = thumb(i, (float)x / w, (float)y / h);
  return t->px;
}

static const uint32_t PRESET[8] = {0xff2d55, 0xff9500, 0xffd60a, 0x30d158, 0x00e5ff, 0x0a84ff, 0xbf5af2, 0xffffff};
static uint32_t *pick_target(void) { return G.pick > 2 ? &G.net.items[G.pick - 3].own : G.pick == 1 ? &cur()->c1 : &cur()->c2; }
static uint32_t hsv(float h, float s, float v) { return dim(mix(hue(h), 0xffffff, s), v); }
static void pick_sync(void) {  // HSV from the color being edited; grey keeps the last hue
  uint32_t c = *pick_target(); float r = (c >> 16 & 255) / 255.f, g = (c >> 8 & 255) / 255.f, b = (c & 255) / 255.f;
  float mx = fmaxf(r, fmaxf(g, b)), d = mx - fminf(r, fminf(g, b));
  G.pv = mx; G.ps = mx > 0 ? d / mx : 0;
  if (d > 0) G.ph = fr((mx == r ? (g - b) / d : mx == g ? 2 + (b - r) / d : 4 + (r - g) / d) / 6.f);
}
static void knob(int x, int y, uint32_t c) { disc(x, y, S(18), 0x111111); disc(x, y, S(16), 0xffffff); disc(x, y, S(10), c); }
static void ring_gap(RECT r, uint32_t c, uint32_t bg) {   // ring with a gap inside it, so it reads on a tile of any color
  rshape(r.left, r.top, rw(r), rh(r), S(8), S(4), bg, 256); rshape(r.left, r.top, rw(r), rh(r), S(8), S(2), c, 256);
}
static void paint_picker(void) {
  RECT p = G.pop, s = G.svr, u = G.hur; uint32_t cur = *pick_target() & 0xffffff, hc = hue(G.ph); wchar_t b[32];
  for (int i = 1; i <= 6; i++) rshape(p.left - i, p.top - i + S(4), rw(p) + 2 * i, rh(p) + 2 * i, S(12) + i, 0, 0, 22);   // soft shadow
  rrect(p.left, p.top, rw(p), rh(p), S(12), C_RAISE);
  rshape(p.left, p.top, rw(p), rh(p), S(12), S(1), 0xffffff, 32);
  for (int y = 0; y < rh(s); y++) {   // saturation left to right, value top to bottom
    float v = 1.f - (float)y / maxi(rh(s) - 1, 1); uint32_t *row = P + (s.top + y) * PW + s.left;
    for (int x = 0; x < rw(s); x++) row[x] = dim(mix(hc, 0xffffff, (float)x / maxi(rw(s) - 1, 1)), v);
  }
  round_corners(s, S(6), C_RAISE);
  knob(s.left + (int)(G.ps * (rw(s) - 1)), s.top + (int)((1 - G.pv) * (rh(s) - 1)), cur);
  for (int x = 0; x < rw(u); x++) fill(u.left + x, u.top, 1, rh(u), hue((float)x / rw(u)));
  round_corners(u, rh(u) / 2, C_RAISE);
  knob(u.left + (int)(G.ph * (rw(u) - 1)), (u.top + u.bottom) / 2, hc);
  for (int i = 0; i < 8; i++) {
    RECT r = G.pre[i]; int on = PRESET[i] == cur;
    rrect(r.left, r.top, rw(r), rh(r), S(8), PRESET[i]);
    if (on || G.hover == 610 + i) ring_gap(r, on ? 0xffffff : C_DIM, C_RAISE);
  }
  swprintf(b, 32, L"#%06X", cur);
  txtr(G.f_ui, C_TEXT, G.hexr, b, 0);
  txtr(G.f_small, C_DIM, G.hexr, G.pick > 2 ? L"Static color" : G.pick == 1 ? L"Color 1" : FX_BACK[G.effect] ? L"Background" : L"Color 2", DT_RIGHT);
}

static int section(int i, const wchar_t *title, const wchar_t *note) {   // card and header; is it open?
  RECT r = G.sec[i]; int x = r.left + S(16), w = rw(r) - S(32), open = !(G.closed >> i & 1), hot = G.hover == 800 + i;
  if (r.bottom <= G.view.top || r.top >= G.view.bottom) return 0;
  card(r, 18);
  if (hot) rrect(r.left + S(4), r.top + S(4), rw(r) - S(8), S(36), S(8), C_RAISE);
  txt(G.f_title, C_TEXT, x, r.top, w, S(44), title, 0);
  txt(G.f_small, C_DIM, x, r.top, w - S(24), S(44), note, DT_RIGHT);
  txt(G.f_mark, hot ? C_TEXT : C_DIM, x + w - S(12), r.top, S(12), S(44), open ? IC_DOWN : IC_RIGHT, DT_CENTER | DT_NOCLIP);
  return open;
}
static void paint_panel(void) {
  wchar_t b[160]; int x = G.panel.left + S(16), w = rw(G.panel) - S(32), n = G.net.nitems;
  clip(G.view);
  if (section(FXS, L"Effects", FX_NAME[G.effect])) for (int i = 0; i < NFX; i++) {
    RECT r = G.fxr[i], t = {r.left, r.top, r.right, r.top + S(40)}; int on = i == G.effect, hot = G.hover == 100 + i;
    if (t.bottom <= CLIP.top || t.top >= CLIP.bottom) continue;
    const uint32_t *px = tile(i, rw(t), rh(t));
    for (int y = maxi(t.top, CLIP.top); px && y < mini(t.bottom, CLIP.bottom); y++) memcpy(P + y * PW + t.left, px + (y - t.top) * rw(t), rw(t) * 4u);
    round_corners(t, S(8), C_PANEL);
    if (on || hot) ring_gap(t, on ? 0xffffff : C_DIM, C_PANEL);
    txt(G.f_cap, on || hot ? C_TEXT : C_DIM, r.left - S(4), t.bottom + S(3), rw(r) + S(8), S(16), FX_NAME[i], DT_CENTER | DT_NOCLIP);
  }
  swprintf(b, 160, L"Preset %d", G.slot[G.effect] + 1);
  if (section(SETS, L"Effect settings", b)) {
    txt(G.f_ui, C_TEXT, x, G.slotr[0].top, w, rh(G.slotr[0]), L"Preset", 0);
    for (int i = 0; i < NPRE; i++) { swprintf(b, 160, L"%d", i + 1); choice(G.slotr[i], i == G.slot[G.effect], 120 + i, b); }
    int any = uses_color(0);
    txtr(G.f_ui, any ? C_TEXT : C_OFF, G.colr, uses_color(1) ? L"Colors" : L"Color", 0);
    if (!any) txtr(G.f_ui, C_OFF, G.colr, G.effect == FIRE ? L"Flame" : L"Full spectrum", DT_RIGHT);
    else swatch(swatch1(), cur()->c1, cur()->rainbow, G.pick == 1, 300);   // rainbow replaces color 1
    if (uses_color(1)) swatch(G.sw2, cur()->c2, 0, G.pick == 2, 301);
    toggle(G.rbw, cur()->rainbow, any, 302, L"Rainbow");
    swprintf(b, 160, L"%.1f\x00d7", cur()->speed); setting(G.spd, cur()->speed / 3.f, 200, L"Speed", b);
    swprintf(b, 160, L"%d%%", (int)(cur()->bright * 100 + .5f)); setting(G.brt, cur()->bright, 201, L"Brightness", b);
    swprintf(b, 160, L"%d fps", G.fps); setting(G.fpsr, (G.fps - 10) / 134.f, 203, L"Frame rate", b);
    const Knob *kn = &FX_SIZE[G.effect], *kf = &FX_FADE[G.effect];
    if (kn->label) { swprintf(b, 160, L"%.0f%ls", cur()->size, kn->unit); setting(G.sizer, (cur()->size - kn->min) / (kn->max - kn->min), 207, kn->label, b); }
    if (kf->label) { swprintf(b, 160, L"%.0f%ls", cur()->fade, kf->unit); setting(G.fader, (cur()->fade - kf->min) / (kf->max - kf->min), 208, kf->label, b); }
    if (!IsRectEmpty(&G.angr)) { swprintf(b, 160, L"%d\x00b0", cur()->ang); setting(G.angr, cur()->ang / 360.f, 206, L"Direction", b); }
    if (!IsRectEmpty(&G.pxr)) {
      swprintf(b, 160, L"%d%%", (int)(cur()->px * 100 + .5f)); setting(G.pxr, cur()->px, 204, L"Center X", b);
      swprintf(b, 160, L"%d%%", (int)(cur()->py * 100 + .5f)); setting(G.pyr, cur()->py, 205, L"Center Y", b);
    }
    if (FX_FLIP[G.effect]) toggle(G.flipr, cur()->flip, 1, 303, FX_FLIP[G.effect]);
  }
  swprintf(b, 160, L"%d", n);
  if (section(DEVS, L"Devices", b)) for (int i = maxi((G.view.top - G.list.top) / G.row_h, 0); i < n; i++) {
    int y = G.list.top + i * G.row_h, h = G.row_h - S(2); Item *it = &G.net.items[i];
    if (y >= G.view.bottom) break;
    if (it->on || i == hot_item()) rrect(G.list.left, y, rw(G.list), h, S(6), it->on ? C_HOT : C_RAISE);
    if (it->hidden) txt(G.f_icon, C_DIM, x, y, w, h, IC_HIDE, DT_RIGHT);
    else { swprintf(b, 160, L"%d", it->n); txt(G.f_small, C_DIM, x, y, w, h, b, DT_RIGHT); }
    txt(G.f_ui, it->hidden ? C_DIM : C_TEXT, x, y, w - S(40), h, item_name(it), DT_END_ELLIPSIS);
    if (it->lab) {   // zone first, then its device: several zones of one long-named device must not look alike
      int zw = text_w(G.f_ui, item_name(it)) + S(8); swprintf(b, 160, L"%.*ls", it->lab - 2, it->name);
      if (zw < w - S(60)) txt(G.f_small, it->hidden ? C_OFF : C_DIM, x + zw, y, w - S(40) - zw, h, b, DT_END_ELLIPSIS);
    }
  }
  clip((RECT){0, 0, PW, PH});
  int vh = rh(G.view);
  if (G.total > vh) { int th = maxi(vh * vh / G.total, S(24)); rrect(G.panel.right + S(6), G.view.top + (vh - th) * G.scroll / (G.total - vh), S(4), th, S(2), 0x4a4a4a); }   // scroll position
}
static void paint_props(void) {   // the selected device's properties; with several selected, what they have in common
  int x = G.dock.left + S(16), w = rw(G.dock) - S(32), ns = nsel(), leds = 0, vis = 0; wchar_t b[160], dev[128] = L""; float v[4];
  Item *it = &G.net.items[G.sel]; EACH_SEL(q) { leds += q->n; vis |= !q->hidden; }
  card(G.dock, 48);
  if (ns > 1) swprintf(b, 160, L"%d devices", ns);
  else MultiByteToWideChar(CP_UTF8, 0, it->key, (int)strcspn(it->key, "|"), dev, 127);   // the device this zone or component belongs to
  const wchar_t *nm = ns > 1 ? b : item_name(it); int sub = dev[0] && wcscmp(nm, dev);
  if (ns > 1) txt(G.f_title, C_TEXT, x, G.dock.top + S(12), w - S(32), S(20), nm, 0);
  else {
    RECT r = G.namer; int ed = G.edit == 424, hot = G.hover == 424, typing = ed && G.typed, nw = rw(r) - S(16) - (ed ? 0 : S(20));   // room for the name; the pencil follows it
    if (ed || hot) rrect(r.left, r.top, rw(r), rh(r), S(6), ed ? C_RAISE : C_HOT);
    if (ed) rshape(r.left, r.top, rw(r), rh(r), S(6), S(1), 0xffffff, 256);
    if (typing) nm = G.ebuf[0] ? G.ebuf : it->name + it->lab;   // all erased: the name it goes back to
    int tw = text_w(G.f_title, nm), over = tw > nw; if (over) tw = nw;
    if (ed && !typing) fill(x - S(2), r.top + S(3), tw + S(4), rh(r) - S(6), 0x5a5a5a);   // selected: typing replaces it
    txt(G.f_title, typing && !G.ebuf[0] ? C_DIM : C_TEXT, x, r.top, nw, rh(r), nm, typing && over && G.ebuf[0] ? DT_RIGHT : DT_END_ELLIPSIS);   // the end stays in view while typing
    if (typing) fill(x + (G.ebuf[0] ? tw + S(1) : -S(1)), r.top + S(4), S(1), rh(r) - S(8), 0xffffff);
    if (!ed) txt(G.f_mark, hot ? C_TEXT : C_DIM, x + tw + S(8), r.top, S(12), rh(r), IC_EDIT, DT_CENTER | DT_NOCLIP);
  }
  swprintf(b, 160, L"%d LED%ls%ls%ls", leds, leds == 1 ? L"" : L"s", sub ? L" \x00b7 " : L"", sub ? dev : L"");
  txt(G.f_small, C_DIM, x, G.dock.top + S(32), w - S(32), S(18), b, DT_END_ELLIPSIS);
  if (G.hover == 405) rrect(G.dockx.left, G.dockx.top, rw(G.dockx), rh(G.dockx), S(6), C_HOT);
  txtr(G.f_mark, G.hover == 405 ? C_TEXT : C_DIM, G.dockx, IC_CLOSE, DT_CENTER);
  int box = sel_box(v, v + 1, v + 2, v + 3);
  for (int i = 0; i < 4; i++) {
    RECT r = G.fld[i]; int ed = G.edit == 420 + i, pad = S(26);
    rrect(r.left, r.top, rw(r), rh(r), S(6), !ed && box && G.hover == 420 + i ? C_HOT : C_RAISE);
    if (ed) rshape(r.left, r.top, rw(r), rh(r), S(6), S(1), 0xffffff, 256);
    swprintf(b, 160, L"%lc", L"XYWH"[i]); txt(G.f_small, C_DIM, r.left + S(8), r.top, S(16), rh(r), b, 0);
    if (!box) wcscpy(b, L"\x2013"); else if (ed && G.ebuf[0]) wcscpy(b, G.ebuf); else swprintf(b, 160, L"%g", roundf(v[i] * 10) / 10);
    int tw = text_w(G.f_ui, b);
    if (ed && !G.ebuf[0]) fill(r.left + pad - S(2), r.top + S(7), tw + S(4), rh(r) - S(14), 0x5a5a5a);   // selected: typing replaces it
    txt(G.f_ui, box ? C_TEXT : C_OFF, r.left + pad, r.top, rw(r) - pad, rh(r), b, 0);
    if (ed && G.ebuf[0]) fill(r.left + pad + tw + S(1), r.top + S(8), S(1), rh(r) - S(16), 0xffffff);
  }
  if (ns == 1) {
    txt(G.f_ui, C_TEXT, x, G.rotr[0].top, w, rh(G.rotr[0]), L"Rotation", 0);
    for (int i = 0; i < 4; i++) { swprintf(b, 160, L"%d\x00b0", i * 90); choice(G.rotr[i], it->rot == i, 410 + i, b); }
    txt(G.f_ui, C_TEXT, x, G.folr.top, w, rh(G.folr), L"Color", 0);
    swatch(G.colbtn, it->own & OWN ? it->own & 0xffffff : C_RAISE, 0, G.pick > 2, 404);   // empty while it follows the effect
    toggle(G.folr, !(it->own & OWN), 1, 406, L"Follow effect");
  }
  if (resizable()) {   // strip length: [ - | 42 | + ]
    txt(G.f_ui, C_TEXT, x, G.minus.top, w, rh(G.minus), L"LEDs", 0);
    rrect(G.minus.left, G.minus.top, G.plus.right - G.minus.left, rh(G.minus), S(6), C_RAISE);
    button(G.minus, 401, IC_MINUS, NULL); button(G.plus, 402, IC_PLUS, NULL);
    swprintf(b, 160, L"%d", it->n); txt(G.f_ui, C_TEXT, G.minus.right, G.minus.top, G.plus.left - G.minus.right, rh(G.minus), b, DT_CENTER);
  }
  toggle(G.visr, vis, 1, 403, L"Visible");
}
static void paint_bar(void) {   // under the canvas: what the mouse and keys do right now, and the snap switch
  static const wchar_t *IDLE[] = {L"Click", L"Edit", L"Drag", L"Move", L"Ctrl+Click", L"Multi-select", L"Ctrl+Z", L"Undo", L"Ctrl+Y", L"Redo", NULL},
                       *ONE[] = {L"Scroll", L"Resize", L"R", L"Rotate", L"H", L"Hide", L"F2", L"Rename", L"Esc", L"Deselect", L"Ctrl+Z", L"Undo", L"Ctrl+Y", L"Redo", NULL},
                       *MANY[] = {L"Scroll", L"Resize", L"H", L"Hide", L"Esc", L"Deselect", L"Ctrl+Z", L"Undo", L"Ctrl+Y", L"Redo", NULL};
  int ns = nsel(), x = G.info.left + S(12), end = G.snapr.left - S(16), h = S(22), y = (G.info.top + G.info.bottom - h) / 2;
  card(G.info, 18);
  if (G.net.nitems) for (const wchar_t **k = ns > 1 ? MANY : ns ? ONE : IDLE; *k; k += 2) {
    int kw = text_w(G.f_small, k[0]) + S(14), lw = text_w(G.f_small, k[1]);
    if (x + kw + S(7) + lw > end - S(12)) break;   // no room: the hint goes as a whole, never cut off
    rrect(x, y, kw, h, S(6), C_RAISE); rshape(x, y, kw, h, S(6), S(1), 0xffffff, 28);
    txt(G.f_small, C_TEXT, x, y, kw, h, k[0], DT_CENTER); x += kw + S(7);
    txt(G.f_small, C_DIM, x, y, lw, h, k[1], DT_NOCLIP); x += lw + S(16);
  }
  fill(end, y, 1, h, C_LINE);
  toggle(G.snapr, G.snap, 1, 703, L"Snap to grid");
}
static void paint_all(void) {
  for (int k = 0; k < G.net.nitems; k++) if (!G.net.items[k].lm) label_mask(&G.net.items[k]);
  layout(); place_labels();
  fill(0, 0, PW, PH, C_BG);
  wchar_t b[160], st[300]; int on = G.net.s != INVALID_SOCKET;
  disc(G.top.left + S(5), (G.top.top + G.top.bottom) / 2, S(8), on ? 0x3ddc84 : G.connecting ? 0xffb020 : 0xff5c5c);
  if (on) swprintf(b, 160, L"OpenRGB \x00b7 %d device%ls%ls", G.nctrl_seen, G.nctrl_seen == 1 ? L"" : L"s", G.net.proto < 6 ? L" \x00b7 update OpenRGB (security)" : L"");
  else swprintf(b, 160, G.connecting ? L"Connecting to OpenRGB\x2026" : L"OpenRGB offline \x00b7 retrying");
  if (G.file[0]) {
    const wchar_t *nm = wcsrchr(G.file, L'\\'), *dot; nm = nm ? nm + 1 : G.file; dot = wcsrchr(nm, L'.');
    swprintf(st, 300, L"%.*ls \x00b7 %ls \x00b7 %ls", mini(dot ? (int)(dot - nm) : 99, 99), nm, G.edited ? L"edited" : L"saved", b);
  } else wcscpy(st, b);
  txt(G.f_ui, C_DIM, G.top.left + S(18), G.top.top, G.loadbtn.left - G.top.left - S(26), rh(G.top), st, DT_END_ELLIPSIS);
  button(G.loadbtn, 701, IC_OPEN, L"Load"); button(G.savebtn, 700, G.saved_at ? IC_CHECK : IC_SAVE, G.saved_at ? L"Saved" : L"Save");
  if (G.file[0]) button(G.asbtn, 702, IC_SAVEAS, L"Save as");
  paint_panel();
  paint_canvas();
  if (nsel()) paint_props();
  paint_bar();
  rrect(G.grip.left + S(4), (G.grip.top + G.grip.bottom) / 2 - S(20), S(4), S(40), S(2), G.hover == 704 || G.drag == 4 ? C_DIM : C_LINE);
  if (G.pick) paint_picker();   // last: it sits over the panel
}

// ---------------------------------------------------------------- input
static int ctrl(void) { return GetKeyState(VK_CONTROL) < 0; }
static int under(int k, POINT p) { RECT r = item_px(&G.net.items[k]); return !G.net.items[k].hidden && PtInRect(&r, p); }
static int item_at(POINT p) {   // a selected device if one is under the pointer, else the one with the nearest LED; with Ctrl always the nearest, so it can be added
  float best = 1e9f, ppu = rw(G.canvas) / CW; int at = -1;
  if (!ctrl()) {
    if (G.sel >= 0 && under(G.sel, p)) return G.sel;
    EACH_SEL(it) if (under((int)(it - G.net.items), p)) return (int)(it - G.net.items);
  }
  for (int k = 0; k < G.net.nitems; k++) if (under(k, p)) {
    if (at < 0) at = k;   // a zone with no LEDs can still be picked
    for (int i = 0; i < G.net.items[k].n; i++) {
      float x, y; led_pos(&G.net.items[k], i, &x, &y); x = G.canvas.left + x * ppu - p.x; y = G.canvas.top + y * ppu - p.y;
      if (x * x + y * y < best) { best = x * x + y * y; at = k; }
    }
  }
  return at;
}
static RECT *slider_px(int id) {
  static RECT none, *r[9] = {&G.spd, &G.brt, &none, &G.fpsr, &G.pxr, &G.pyr, &G.angr, &G.sizer, &G.fader}; return r[id - 200];
}
static int hit(int x, int y) {
  POINT p = {x, y};
  if (G.pick) {   // the open popover sits on top of everything under it
    RECT sv = G.svr, hu = G.hur; InflateRect(&sv, S(4), S(4)); InflateRect(&hu, S(4), S(6));
    if (PtInRect(&sv, p)) return 600;
    if (PtInRect(&hu, p)) return 601;
    for (int i = 0; i < 8; i++) if (PtInRect(&G.pre[i], p)) return 610 + i;
    if (PtInRect(&G.pop, p)) return 602;
  }
  if (PtInRect(&G.savebtn, p)) return 700;
  if (PtInRect(&G.loadbtn, p)) return 701;
  if (PtInRect(&G.asbtn, p)) return 702;
  if (PtInRect(&G.snapr, p)) return 703;
  if (PtInRect(&G.grip, p)) return 704;
  int ns = nsel();
  if (ns && PtInRect(&G.dock, p)) {
    if (PtInRect(&G.dockx, p)) return 405;
    if (PtInRect(&G.namer, p)) return 424;
    if (PtInRect(&G.visr, p)) return 403;
    float b[4]; int box = sel_box(b, b + 1, b + 2, b + 3);
    for (int i = 0; i < 4; i++) {
      if (box && PtInRect(&G.fld[i], p)) return 420 + i;
      if (ns == 1 && PtInRect(&G.rotr[i], p)) return 410 + i;   // rotation, color and length are for one device
    }
    if (ns == 1 && PtInRect(&G.colbtn, p)) return 404;
    if (ns == 1 && PtInRect(&G.folr, p)) return 406;
    if (resizable() && PtInRect(&G.minus, p)) return 401;
    if (resizable() && PtInRect(&G.plus, p)) return 402;
    return 0;
  }
  if (PtInRect(&G.view, p)) {
    for (int i = 0; i < 3; i++) if (PtInRect(&G.sec[i], p) && y < G.sec[i].top + S(44)) return 800 + i;
    for (int i = 0; i < NFX; i++) if (PtInRect(&G.fxr[i], p)) return 100 + i;
    for (int i = 0; i < NPRE; i++) if (PtInRect(&G.slotr[i], p)) return 120 + i;
    for (int i = 200; i <= 208; i++) { RECT r = *slider_px(i); if (!IsRectEmpty(&r)) { InflateRect(&r, S(8), S(6)); if (PtInRect(&r, p)) return i; } }
    RECT s0 = swatch1();
    if (uses_color(0) && PtInRect(&s0, p)) return 300;
    if (uses_color(1) && PtInRect(&G.sw2, p)) return 301;
    if (uses_color(0) && PtInRect(&G.rbw, p)) return 302;
    if (PtInRect(&G.flipr, p)) return 303;
    if (PtInRect(&G.list, p)) { int i = (y - G.list.top) / G.row_h; return i < G.net.nitems ? 1000 + i : 0; }
    return 0;
  }
  float bx, by, bw, bh; if (sel_box(&bx, &by, &bw, &bh)) { RECT hr = handle_px(box_px(bx, by, bw, bh)); if (PtInRect(&hr, p)) return 500; }
  int k = item_at(p);
  return k >= 0 ? 2000 + k : PtInRect(&G.canvas, p) ? 1 : 0;
}
static void redraw(void) { G.full = 1; InvalidateRect(G.hwnd, NULL, FALSE); }
// While dragging, the next frame repaints: a mouse reports up to 1000 moves a second. At a low frame rate that would lag, so repaint now.
static void redraw_drag(void) { if (G.fps < 30) redraw(); else G.full = 1; }
static void set_slider(int id, int x) {
  RECT r = *slider_px(id); float k = clampf((float)(x - r.left) / rw(r), 0, 1);
  if (id == 200) cur()->speed = k < 0.02f ? 0 : 3.f * k; else if (id == 201) cur()->bright = k; else if (id == 204) cur()->px = k; else if (id == 205) cur()->py = k;
  else if (id == 206) { int d = (int)(360 * k + .5f), m = (d + 22) / 45 * 45; cur()->ang = (abs(d - m) < 4 ? m : d); }   // drawn to the eighths of a turn; the wheel reaches every degree
  else if (id == 207) cur()->size = roundf(FX_SIZE[G.effect].min + k * (FX_SIZE[G.effect].max - FX_SIZE[G.effect].min));
  else if (id == 208) cur()->fade = roundf(FX_FADE[G.effect].min + k * (FX_FADE[G.effect].max - FX_FADE[G.effect].min));
  else G.fps = 10 + (int)(134 * k + .5f);
  mark_dirty();
}
static void pick_set(uint32_t c) {
  *pick_target() = G.pick > 2 ? c | OWN : c;   // picking a color for a device also stops it following the effect
  if (G.pick == 1) cur()->rainbow = 0;   // rainbow replaces color 1: editing it means you want it seen
  mark_dirty();
}
static void pick_at(int x, int y) {   // G.drag 10: saturation/value square, 11: hue bar
  if (G.drag == 10) { G.ps = clampf((float)(x - G.svr.left) / rw(G.svr), 0, 1); G.pv = 1.f - clampf((float)(y - G.svr.top) / rh(G.svr), 0, 1); }
  else G.ph = clampf((float)(x - G.hur.left) / rw(G.hur), 0, 0.999f);
  pick_set(hsv(G.ph, G.ps, G.pv));
}
static void opened(const wchar_t *f) {   // f is now the open layout and matches the screen
  if (f != G.file) wcscpy(G.file, f);
  touch(); G.edited = 0; layout();
}
// Save writes straight to the open layout file; with none open, and for Save as, it asks where.
// What is on screen is also kept in canvas-led.cfg on its own, so it survives an exit without Save.
enum { SAVE, LOAD, SAVE_AS };
static void layout_file(int op) {
  wchar_t f[MAX_PATH]; wcscpy(f, G.file[0] ? G.file : L"layout.cfg");
  OPENFILENAMEW o = {sizeof o}; o.hwndOwner = G.hwnd; o.lpstrFile = f; o.nMaxFile = MAX_PATH; o.lpstrDefExt = L"cfg";
  o.lpstrFilter = L"Canvas LED layout (*.cfg)\0*.cfg\0All files\0*.*\0";
  if (op != LOAD) {
    o.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
    if ((op == SAVE_AS || !G.file[0]) && !GetSaveFileNameW(&o)) return;
    if (save_cfg_to(f, 0)) { opened(f); G.saved_at = GetTickCount() | 1; } else MessageBoxW(G.hwnd, L"Could not save the layout there.", L"Canvas LED", MB_ICONWARNING);
    return;
  }
  f[0] = 0; o.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&o)) return;
  char head[8] = ""; FILE *t = _wfopen(f, L"r"); if (t) { fread(head, 1, 7, t); fclose(t); }   // every layout starts with its effect
  if (strcmp(head, "effect\t")) { MessageBoxW(G.hwnd, L"That file is not a Canvas LED layout.", L"Canvas LED", MB_ICONWARNING); return; }   // Save would overwrite it
  checkpoint(0); G.undo[G.nundo - 1].load = 1; mark_dirty();   // a load can be undone like any other change
  for (int i = 0; i < G.nshapes; i++) free(G.shapes[i].xy);
  free(G.shapes); G.shapes = NULL; G.nshapes = 0; G.nsaved = 0;
  load_cfg(f, 0);
  for (int k = 0; k < G.net.nitems; k++) { int i = find_saved(G.net.items[k].key); if (i >= 0) put_pose(&G.net.items[k], &G.saved[i]); }
  G.pick = 0; opened(f);
  reconnect_now();   // re-enumerate so the file's fan/strip shapes split their zones
}
static void transform(Item *it, int rot, float k) {  // rotate/scale about the item's center
  float w0, h0, w1, h1; isize(it, &w0, &h0);
  it->rot = (it->rot + rot) & 3; it->sx = clampf(it->sx * k, 0.2f, 60.f); it->sy = clampf(it->sy * k, 0.2f, 60.f);
  isize(it, &w1, &h1); it->x += (w0 - w1) / 2; it->y += (h0 - h1) / 2;
  clamp_item(it); mark_dirty();
}
static void edit_end(int keep) {   // closes the field being typed into
  if (keep && G.edit == 424 && G.typed) {
    Item *it = &G.net.items[G.sel]; const wchar_t *s = G.ebuf; while (*s == ' ') s++;
    size_t n = wcslen(s); while (n && s[n - 1] == ' ') n--;
    checkpoint(0); memset(it->alias, 0, sizeof it->alias); memcpy(it->alias, s, n * sizeof *s);
    free(it->lm); it->lm = NULL; mark_dirty(); G.full = 1;
  }
  else if (keep && G.edit && G.ebuf[0]) { checkpoint(0); set_field(G.edit - 420, wcstof(G.ebuf, NULL)); mark_dirty(); }
  G.edit = G.typed = 0; G.ebuf[0] = 0;
}
static HFONT font(float px, int weight, const wchar_t *face, const wchar_t *older) {   // older: the face to use before Windows 11
  for (int i = 0;; i++) {
    wchar_t got[LF_FACESIZE]; HFONT f = CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, i ? older : face);
    SelectObject(G.mdc, f); GetTextFaceW(G.mdc, LF_FACESIZE, got);   // GDI substitutes a missing face silently
    if (i || !_wcsicmp(got, face)) return f;
    SelectObject(G.mdc, GetStockObject(SYSTEM_FONT)); DeleteObject(f);
  }
}
static void make_fonts(void) {
  HFONT *f[6] = {&G.f_ui, &G.f_small, &G.f_title, &G.f_cap, &G.f_icon, &G.f_mark};
  SelectObject(G.mdc, GetStockObject(SYSTEM_FONT));
  for (int i = 0; i < 6; i++) if (*f[i]) DeleteObject(*f[i]);
  for (int k = 0; k < G.net.nitems; k++) { free(G.net.items[k].lm); G.net.items[k].lm = NULL; }
  G.f_ui = font(14, FW_NORMAL, L"Segoe UI Variable Text", L"Segoe UI");
  G.f_small = font(12, FW_NORMAL, L"Segoe UI Variable Text", L"Segoe UI");
  G.f_title = font(14, FW_SEMIBOLD, L"Segoe UI Variable Text Semibold", L"Segoe UI");
  G.f_cap = font(11, FW_NORMAL, L"Segoe UI Variable Small", L"Segoe UI");
  G.f_icon = font(16, FW_NORMAL, L"Segoe Fluent Icons", L"Segoe MDL2 Assets");
  G.f_mark = font(11, FW_NORMAL, L"Segoe Fluent Icons", L"Segoe MDL2 Assets");
}
static void make_buffer(int w, int h) {
  BITMAPINFO bi = {0}; void *bits;
  bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
  HBITMAP nb = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0); if (!nb) return;
  SelectObject(G.mdc, nb); if (G.bmp) DeleteObject(G.bmp);
  G.bmp = nb; P = bits; PW = w; PH = h; G.W = w; G.H = h; clip((RECT){0, 0, w, h});
}

// Frame clock: a high-resolution waitable timer (no timeBeginPeriod) gives evenly spaced frames at G.fps.
// It only posts a message; all state lives on the UI thread. At most one frame is in flight, so a busy UI never builds a backlog.
static DWORD WINAPI pace_thread(LPVOID hwnd) {
  HANDLE t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!t) t = CreateWaitableTimerW(NULL, FALSE, NULL);   // pre-1803 Windows: coarser but works
  LARGE_INTEGER q, next, now; QueryPerformanceFrequency(&q); QueryPerformanceCounter(&next);
  for (;;) {
    next.QuadPart += q.QuadPart / G.fps;                 // absolute schedule: no drift
    QueryPerformanceCounter(&now);
    LONGLONG wait = (next.QuadPart - now.QuadPart) * 10000000 / q.QuadPart;   // 100 ns units
    if (wait < -1000000) next = now;                     // fell >100 ms behind: resync instead of bursting
    if (wait > 0) { LARGE_INTEGER due = {.QuadPart = -wait}; if (SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(t, INFINITE); }
    if (!InterlockedExchange(&G.frame_pending, 1)) PostMessageW(hwnd, WM_FRAME, 0, 0);
  }
}

// 1 when no point of a 5x5 grid over the canvas shows our window (other windows cover it). A disabled window (modal dialog) counts as visible: WindowFromPoint skips it.
static int covered(void) {
  HWND hwnd = G.hwnd;
  if (!IsWindowEnabled(hwnd)) return 0;
  for (int i = 0; i < 25; i++) {
    POINT p = {G.canvas.left + (G.canvas.right - G.canvas.left) * (i % 5 * 2 + 1) / 10, G.canvas.top + (G.canvas.bottom - G.canvas.top) * (i / 5 * 2 + 1) / 10};
    ClientToScreen(hwnd, &p);
    HWND w = WindowFromPoint(p);
    if (w && GetAncestor(w, GA_ROOT) == hwnd) return 0;
  }
  return 1;
}

static UINT taskbar_msg;   // "TaskbarCreated": Explorer (re)started, so the tray icon has to be added again
static void tray_add(HWND hwnd) {
  NOTIFYICONDATAW nid = {sizeof nid, hwnd, 1, NIF_ICON | NIF_MESSAGE | NIF_TIP, WM_TRAY, LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1))};
  wcscpy(nid.szTip, L"Canvas LED"); Shell_NotifyIconW(NIM_ADD, &nid);
}
// "Start with Windows": a Run entry of the current user that starts this exe in the tray. An entry for an exe that has moved counts as off.
static int autostart(int toggle) {
  static const wchar_t *RUN = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", *NAME = L"Canvas LED";
  wchar_t exe[MAX_PATH], want[MAX_PATH + 16], have[MAX_PATH + 16]; DWORD sz = sizeof have;
  if (GetModuleFileNameW(NULL, exe, MAX_PATH) >= MAX_PATH) return 0;
  swprintf(want, MAX_PATH + 16, L"\"%ls\" --tray", exe);
  int on = !RegGetValueW(HKEY_CURRENT_USER, RUN, NAME, RRF_RT_REG_SZ, NULL, have, &sz) && !_wcsicmp(have, want);
  if (toggle && on) RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN, NAME);
  else if (toggle) RegSetKeyValueW(HKEY_CURRENT_USER, RUN, NAME, REG_SZ, want, (DWORD)(wcslen(want) + 1) * sizeof(wchar_t));
  return on;
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == taskbar_msg && msg) { tray_add(hwnd); return 0; }
  switch (msg) {
  case WM_CREATE: {
    G.hwnd = hwnd; G.s = GetDpiForWindow(hwnd) / 96.f;
    BOOL dark = TRUE; COLORREF cap = cref(C_BG);
    // dwmapi is not a KnownDLL: load it from System32 only, so a planted dwmapi.dll next to the exe never runs
    HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HRESULT (WINAPI *set_attr)(HWND, DWORD, LPCVOID, DWORD) = dwm ? (void *)GetProcAddress(dwm, "DwmSetWindowAttribute") : NULL;
    if (set_attr) {
      set_attr(hwnd, 20, &dark, sizeof dark);                 // DWMWA_USE_IMMERSIVE_DARK_MODE
      set_attr(hwnd, 35, &cap, sizeof cap);                   // DWMWA_CAPTION_COLOR (Win11)
    }
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    int (WINAPI *app_mode)(int) = ux ? (void *)GetProcAddress(ux, MAKEINTRESOURCEA(135)) : NULL;
    if (app_mode) app_mode(1);                                // SetPreferredAppMode(AllowDark), ordinal only: the tray menu follows Windows' dark mode
    G.mdc = CreateCompatibleDC(NULL); SetBkMode(G.mdc, TRANSPARENT);
    make_fonts();
    tray_add(hwnd);
    HANDLE th = CreateThread(NULL, 0, pace_thread, hwnd, 0, NULL);
    if (th) { SetThreadPriority(th, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(th); }
    return 0;
  }
  case WM_SIZE:
    // the whole layout moves with the size: repaint all of it now, not just the newly exposed strip, so a live resize never shows stale pieces
    if (LOWORD(lp) && HIWORD(lp)) { make_buffer(LOWORD(lp), HIWORD(lp)); layout(); InvalidateRect(hwnd, NULL, FALSE); UpdateWindow(hwnd); }
    return 0;
  case WM_DPICHANGED: {
    RECT *r = (RECT *)lp; G.s = HIWORD(wp) / 96.f; make_fonts();
    SetWindowPos(hwnd, NULL, r->left, r->top, rw(*r), rh(*r), SWP_NOZORDER | SWP_NOACTIVATE);
    layout(); redraw(); return 0;
  }
  case WM_GETMINMAXINFO: ((MINMAXINFO *)lp)->ptMinTrackSize = (POINT){S(860), S(656)}; return 0;
  case WM_ERASEBKGND: return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
    if (P) {
      GdiFlush();
      if (G.full) { paint_all(); G.full = 0; } else paint_canvas();
      BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, rw(ps.rcPaint), rh(ps.rcPaint), G.mdc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
    }
    EndPaint(hwnd, &ps); return 0;
  }
  case WM_FRAME: {
    G.frame_pending = 0;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double dt = (double)(now.QuadPart - G.last.QuadPart) / G.qpf.QuadPart; G.last = now;
    *clk() += fmin(dt, 0.1) * cur()->speed;
    G.tick++; tick_leds();
    if (G.net.s == INVALID_SOCKET && !G.connecting && GetTickCount() - G.last_try >= 3000) {
      G.connecting = 1; G.full = 1;
      HANDLE th = CreateThread(NULL, 0, net_thread, hwnd, 0, NULL);
      if (th) CloseHandle(th); else G.connecting = 0;
    }
    if (G.dirty && GetTickCount() - G.dirty_at > 800) save_cfg();
    if (G.saved_at && (int)(GetTickCount() - G.saved_at) > 2000) { G.saved_at = 0; G.full = 1; }
    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {   // hidden in the tray: keep the LEDs running, skip repaints
      if (G.full) InvalidateRect(hwnd, NULL, FALSE);
      else if ((cur()->speed && (G.effect || cur()->rainbow) && !covered()) || G.blink || G.tick % 16 == 0) { RECT r = G.canvas; InflateRect(&r, 1, 1); InvalidateRect(hwnd, &r, FALSE); }
    }
    return 0;
  }
  case WM_NET:
    G.connecting = 0; G.full = 1;
    if (lp) { Net *n = (Net *)lp; G.nctrl_seen = n->nctrl; adopt(n); G.last_send = 0; if (G.net.again && G.net.s != INVALID_SOCKET) reconnect_now(); }   // closed: adopt resized a strip and reads it again itself, a little later
    else { G.last_try = GetTickCount(); if ((int)(G.last_try - G.launch_at) >= 0) launch_openrgb(); }
    return 0;
  case WM_LBUTTONDOWN: {
    int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp), h = hit(x, y);
    SetFocus(hwnd); edit_end(1);
    if (G.pick && (h < 600 || h >= 620)) {   // a click outside closes the picker; on its own swatch that is all it does
      int was = G.pick; G.pick = 0;
      if (h == 299 + was || (h == 404 && was > 2)) { redraw(); return 0; }
    }
    if (h == 1 || h == 500 || h >= 1000) G.in_list = h >= 1000 && h < 2000;
    if ((h >= 100 && h <= 208) || h == 302 || h == 303 || h == 403 || h == 406 || (h >= 410 && h < 424) || h == 500 || h >= 2000) checkpoint(0);
    if (h >= 100 && h < 100 + NFX) { G.effect = h - 100; mark_dirty(); }
    else if (h >= 120 && h < 120 + NPRE) { G.slot[G.effect] = h - 120; mark_dirty(); }
    else if (h >= 200 && h <= 208) { G.slider = h; SetCapture(hwnd); set_slider(h, x); }
    else if (h == 300 || h == 301) { checkpoint(0); G.pick = h - 299; pick_sync(); }
    else if (h == 404) { checkpoint(0); G.pick = 3 + G.sel; pick_sync(); }
    else if (h == 405) select_only(-1);
    else if (h == 424) G.edit = 424;
    else if (h == 406) { G.net.items[G.sel].own ^= OWN; mark_dirty(); }
    else if (h >= 410 && h < 414) transform(&G.net.items[G.sel], h - 410 - G.net.items[G.sel].rot, 1);
    else if (h >= 420 && h < 424) {   // drag to change it, click to type; the drag's own step is already on the undo list
      float v[4]; sel_box(v, v + 1, v + 2, v + 3);
      G.drag = 20 + h - 420; G.moved = 0; G.dox = x; G.doy = v[h - 420]; SetCapture(hwnd);
    }
    else if (h == 703 || (h >= 800 && h < 803)) { if (h == 703) G.snap ^= 1; else G.closed ^= 1 << (h - 800); G.dirty = 1; G.dirty_at = GetTickCount(); }   // not part of the layout file: it does not count as edited
    else if (h == 704) { G.drag = 4; G.dox = x - G.panel.left; SetCapture(hwnd); }
    else if (h == 600 || h == 601) { G.drag = 10 + h - 600; SetCapture(hwnd); pick_at(x, y); }
    else if (h >= 610 && h < 618) { pick_set(PRESET[h - 610]); pick_sync(); }
    else if (h >= 700 && h <= 702) layout_file(h - 700);
    else if (h == 302) { cur()->rainbow = !cur()->rainbow; mark_dirty(); }
    else if (h == 303) { cur()->flip ^= 1; mark_dirty(); }
    else if (h == 403) { hide_sel(); mark_dirty(); }
    else if (h == 500) {   // resize: remember where in the handle it was grabbed so the corner doesn't jump
      float ppu = rw(G.canvas) / CW, bx, by, w, hh; sel_box(&bx, &by, &w, &hh);
      G.drag = 2; SetCapture(hwnd);
      G.dox = (x - G.canvas.left) / ppu - (bx + w); G.doy = (y - G.canvas.top) / ppu - (by + hh);
    }
    else if (h == 401 || h == 402) resize_zone(&G.net.items[G.sel], (h == 401 ? -1 : 1) * (wp & MK_SHIFT ? 10 : 1));
    else if (h >= 1000 && ctrl()) select_toggle(h % 1000);
    else if (h >= 2000) {
      Item *it = &G.net.items[h - 2000]; float ppu = rw(G.canvas) / CW;
      G.was_sel = it->on && nsel() == 1; G.moved = 0; G.drag = 1;
      if (it->on) G.sel = h - 2000; else select_only(h - 2000);   // pressing one of several keeps them all, to drag them
      SetCapture(hwnd);
      G.dox = (x - G.canvas.left) / ppu - it->x; G.doy = (y - G.canvas.top) / ppu - it->y;
    } else if (h >= 1000 && h < 2000) { select_only(h - 1000); reveal(G.sel); }
    else if (h == 1 && !ctrl()) { select_only(-1); G.drag = 3; G.dox = x; G.doy = y; SetRectEmpty(&G.box); SetCapture(hwnd); }
    redraw(); return 0;
  }
  case WM_MOUSEMOVE: {
    int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
    if (!G.tracking) { TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, hwnd, 0}; TrackMouseEvent(&t); G.tracking = 1; }
    if (G.slider) { set_slider(G.slider, x); redraw_drag(); }
    else if (G.drag >= 20) {
      if (!G.moved && abs(x - (int)G.dox) < S(3)) return 0;   // a click, not a drag yet
      G.moved = 1; set_field(G.drag - 20, roundf(G.doy + (x - G.dox) / S(2))); mark_dirty(); redraw_drag();
    }
    else if (G.drag >= 10) { pick_at(x, y); redraw_drag(); }
    else if (G.drag == 2 && G.sel >= 0) {   // corner drag sets the box size; X and Y scale independently
      float ppu = rw(G.canvas) / CW, bx, by, w, h; if (!sel_box(&bx, &by, &w, &h)) return 0;
      float cx = snap((x - G.canvas.left) / ppu - G.dox), cy = snap((y - G.canvas.top) / ppu - G.doy);
      if (G.snap) { cx = fmaxf(cx, (floorf(bx / GRID) + 1) * GRID); cy = fmaxf(cy, (floorf(by / GRID) + 1) * GRID); }   // never past the first grid line, or a thin device would collapse
      scale_sel(bx, by, clampf(cx - bx, 1, CW - bx) / w, clampf(cy - by, 1, CH - by) / h, 0);
      mark_dirty(); redraw_drag();
    } else if (G.drag == 4) {   // like the cards' folds, not part of the layout file
      G.side = (int)(panel_w(G.panel.right - x + (int)G.dox) / G.s + 0.5f); G.dirty = 1; G.dirty_at = GetTickCount(); redraw_drag();
    } else if (G.drag == 3) {
      RECT r = {mini(x, (int)G.dox), mini(y, (int)G.doy), maxi(x, (int)G.dox), maxi(y, (int)G.doy)}, o;
      IntersectRect(&G.box, &r, &G.canvas); select_only(-1);
      for (int k = 0; k < G.net.nitems; k++) { r = item_px(&G.net.items[k]); if (!G.net.items[k].hidden && IntersectRect(&o, &r, &G.box)) { G.net.items[k].on = 1; G.sel = k; } }
      redraw_drag();
    } else if (G.drag && G.sel >= 0) {
      Item *it = &G.net.items[G.sel]; float ppu = rw(G.canvas) / CW;
      float nx = roundf((x - G.canvas.left) / ppu - G.dox), ny = roundf((y - G.canvas.top) / ppu - G.doy);   // snap to whole canvas units
      if (!G.moved && fabsf(nx - it->x) < 1 && fabsf(ny - it->y) < 1) return 0;   // a click, not a drag yet
      float bx, by, w, h; if (!sel_box(&bx, &by, &w, &h)) return 0;
      G.moved = 1; move_sel(snap(bx + nx - it->x) - bx, snap(by + ny - it->y) - by);   // the corner of the box around the selection lands on the grid
      mark_dirty(); redraw_drag();
    } else { int h = hit(x, y); if (h != G.hover) { G.hover = h; redraw(); } }
    return 0;
  }
  case WM_SETCURSOR:
    if (LOWORD(lp) == HTCLIENT) {
      POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
      int h = G.drag == 2 ? 500 : G.drag == 4 ? 704 : G.drag >= 20 ? 400 + G.drag : G.drag ? 0 : hit(p.x, p.y);
      if (h == 500 || h == 704 || (h >= 420 && h <= 424)) { SetCursor(LoadCursor(NULL, h == 500 ? IDC_SIZENWSE : h == G.edit || h == 424 ? IDC_IBEAM : IDC_SIZEWE)); return TRUE; }
    }
    break;
  case WM_MOUSELEAVE: G.tracking = 0; if (G.hover) { G.hover = 0; redraw(); } return 0;
  case WM_LBUTTONUP:
    if (G.drag == 1 && G.was_sel && !G.moved) {   // clicking the selected device again steps to the next one stacked under the pointer
      POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; int n = G.net.nitems;
      for (int j = 1; j < n; j++) { int k = (G.sel - j + n) % n; if (under(k, p)) { select_only(k); break; } }
    }
    if (G.drag == 1 && !G.moved) { select_only(G.sel); G.blink = &G.net.items[G.sel]; G.blink_at = GetTickCount(); }
    if (G.drag >= 20 && !G.moved) G.edit = 400 + G.drag;
    if (G.drag || G.slider) { G.drag = G.slider = 0; ReleaseCapture(); redraw(); }
    return 0;
  case WM_MOUSEWHEEL: {
    POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; ScreenToClient(hwnd, &p);
    int d = GET_WHEEL_DELTA_WPARAM(wp), h = hit(p.x, p.y);
    if (h >= 2000 || h == 500) {
      edit_end(1);   // before the selection can change under the field
      if (h != 500 && !G.net.items[h - 2000].on) select_only(h - 2000);
      G.in_list = 0; checkpoint(1);
      float k = powf(1.1f, d / 120.f), bx, by, bw, bh;
      if (nsel() == 1) transform(&G.net.items[G.sel], 0, k);
      else if (sel_box(&bx, &by, &bw, &bh)) { scale_sel(bx + bw / 2, by + bh / 2, k, k, 1); mark_dirty(); }
    }
    else if (h >= 420 && h < 424) { float v[4]; sel_box(v, v + 1, v + 2, v + 3); edit_end(0); checkpoint(h); set_field(h - 420, roundf(v[h - 420] + d / 120.f)); mark_dirty(); }
    else if (h == 206 && G.hover == 206) { checkpoint(3); cur()->ang = ((cur()->ang + 3600 + d / 120 * (GetKeyState(VK_SHIFT) < 0 ? 10 : 1)) % 360); mark_dirty(); }
    // no hover until the mouse moves: a slider that scrolls in under the pointer must not take over the wheel
    else if (PtInRect(&G.view, p) && h / 100 != 6) { G.scroll = maxi(G.scroll - d * S(60) / 120, 0); G.hover = G.pick = 0; }
    redraw(); return 0;
  }
  case WM_CHAR: {   // only a field being typed into takes text; the keys below do the rest
    size_t n = wcslen(G.ebuf); if (!G.edit) return 0;
    if (G.edit == 424 && (wp >= ' ' || wp == VK_BACK)) {   // two halves of a character outside the BMP come one by one, and go together
      if (wp == VK_BACK) { if (n > 1 && IS_LOW_SURROGATE(G.ebuf[n - 1])) n--; if (n) G.ebuf[n - 1] = 0; }
      else if (IS_LOW_SURROGATE(wp) ? n && IS_HIGH_SURROGATE(G.ebuf[n - 1]) : wp != 127 && n + IS_HIGH_SURROGATE(wp) < ALIAS - 1) { G.ebuf[n] = (wchar_t)wp; G.ebuf[n + 1] = 0; }
      G.typed = 1;
    }
    else if ((wp >= '0' && wp <= '9') || wp == '.') { if (n < 6) { G.ebuf[n] = (wchar_t)wp; G.ebuf[n + 1] = 0; } }
    else if (wp == VK_BACK && n) G.ebuf[n - 1] = 0;
    else if (wp == VK_TAB && G.edit < 424) { int i = G.edit - 420, k = GetKeyState(VK_SHIFT) < 0 ? 3 : 1; edit_end(1); G.edit = 420 + (i + k) % 4; }
    else if (wp == VK_RETURN || wp == VK_ESCAPE || wp == VK_TAB) edit_end(wp != VK_ESCAPE);
    redraw(); return 0;
  }
  case WM_KILLFOCUS: edit_end(1); redraw(); return 0;   // hiding or leaving the window keeps what was typed
  case WM_KEYDOWN:
    if (G.edit) {
      if (!ctrl() || wp == VK_CONTROL || GetKeyState(VK_MENU) < 0) return 0;   // Ctrl with Alt is AltGr, which types letters
      edit_end(1); redraw();
    }
    if (ctrl()) {
      if (wp == 'Z' || wp == 'Y') { if (wp == 'Z' ? undo_step() : redo_step()) { if (G.pick) pick_sync(); redraw(); } }
      else if (wp == 'S' || wp == 'O') layout_file(wp == 'O' ? LOAD : GetKeyState(VK_SHIFT) < 0 ? SAVE_AS : SAVE);
      return 0;
    }
    if (wp == VK_ESCAPE && G.pick) { G.pick = 0; redraw(); return 0; }
    if (G.sel < 0) return 0;
    if (wp == VK_F2 && nsel() == 1 && !G.drag) { edit_end(0); G.edit = 424; G.pick = 0; redraw(); return 0; }
    if (G.in_list && (wp == VK_UP || wp == VK_DOWN)) {
      select_only(clampi(G.sel + (wp == VK_UP ? -1 : 1), 0, G.net.nitems - 1));
      G.pick = 0; reveal(G.sel);
      redraw(); return 0;
    }
    {
      Item *it = &G.net.items[G.sel]; int big = GetKeyState(VK_SHIFT) < 0; float st = big ? 10.f : 1.f;
      if (nsel() > 1 && (wp == 'R' || wp == VK_OEM_PLUS || wp == VK_ADD || wp == VK_OEM_MINUS || wp == VK_SUBTRACT)) return 0;   // these are for one device
      if (wp == 'R' || wp == 'H') checkpoint(0);
      else if (wp >= VK_LEFT && wp <= VK_DOWN) checkpoint(2);
      switch (wp) {
      case 'R': transform(it, 1, 1); break;
      case 'H': hide_sel(); break;
      case VK_ESCAPE: select_only(-1); break;
      case VK_LEFT: move_sel(-st, 0); break;
      case VK_RIGHT: move_sel(st, 0); break;
      case VK_UP: move_sel(0, -st); break;
      case VK_DOWN: move_sel(0, st); break;
      case VK_OEM_PLUS: case VK_ADD: resize_zone(it, big ? 10 : 1); break;
      case VK_OEM_MINUS: case VK_SUBTRACT: resize_zone(it, big ? -10 : -1); break;
      default: return 0;
      }
      if (G.sel >= 0) mark_dirty();
      redraw();
    }
    return 0;
  case WM_CLOSE:   // X hides to the tray; only the tray's Exit really quits
    if (quitting) return DefWindowProcW(hwnd, msg, wp, lp);
    ShowWindow(hwnd, SW_HIDE); return 0;
  case WM_TRAY:
    if (LOWORD(lp) == WM_LBUTTONUP) { ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }
    else if (LOWORD(lp) == WM_RBUTTONUP) {
      HMENU m = CreatePopupMenu(); POINT p; GetCursorPos(&p);
      AppendMenuW(m, MF_STRING, IDM_SHOW, L"Show"); AppendMenuW(m, autostart(0) ? MF_CHECKED : MF_STRING, IDM_AUTOSTART, L"Start with Windows"); AppendMenuW(m, MF_SEPARATOR, 0, NULL); AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
      SetForegroundWindow(hwnd);   // required, or the menu does not dismiss on outside click
      TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, NULL); DestroyMenu(m);
    }
    return 0;
  case WM_COMMAND:
    if (LOWORD(wp) == IDM_SHOW) { ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }
    else if (LOWORD(wp) == IDM_AUTOSTART) autostart(1);
    else if (LOWORD(wp) == IDM_EXIT) { quitting = 1; DestroyWindow(hwnd); }
    return 0;
  case WM_ENDSESSION: if (wp && G.dirty) save_cfg(); return 0;   // shutdown and sign-out never send WM_DESTROY
  case WM_DESTROY: {
    NOTIFYICONDATAW nid = {sizeof nid, hwnd, 1}; Shell_NotifyIconW(NIM_DELETE, &nid);
    save_cfg(); PostQuitMessage(0); return 0;
  }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
  (void)hp;
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);   // DLLs loaded from here on never come from the exe's folder (often Downloads)
  if (!strcmp(cmd, "--install")) {
#ifdef BUNDLE
    return install_bundle();
#else
    return 2;  // this build carries no OpenRGB: setup.ps1 falls back to winget
#endif
  }
  // One instance: closing only hides to the tray, and a second copy would fight the first over the LEDs and canvas-led.cfg.
  // The mutex settles near-simultaneous starts, before either has a window; Windows frees it when the process ends.
  int running = !CreateMutexW(NULL, FALSE, L"CanvasLED") || GetLastError() == ERROR_ALREADY_EXISTS;
  HWND other = FindWindowW(L"CanvasLED", NULL); int tray = !strcmp(cmd, "--tray");
  if (other) {
    DWORD pid; GetWindowThreadProcessId(other, &pid); AllowSetForegroundWindow(pid);
    if (!tray) PostMessageW(other, WM_COMMAND, IDM_SHOW, 0);
  }
  if (other || running) return 0;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
  fx_defaults(); G.fps = 60; G.effect = SWEEP;
  G.sel = -1; G.net.s = INVALID_SOCKET; G.last_try = GetTickCount() - 3000;
  QueryPerformanceFrequency(&G.qpf); QueryPerformanceCounter(&G.last);
  wchar_t cfg[MAX_PATH + 32]; cfg_path(cfg, L"canvas-led.cfg"); load_cfg(cfg, 1);
  G.launch_at = GetTickCount() + (tray ? 30000 : 0);   // at sign-in, give an OpenRGB that also starts then time to come up
  taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
  WNDCLASSW wc = {0};
  wc.lpfnWndProc = wndproc; wc.hInstance = hi; wc.lpszClassName = L"CanvasLED";
  wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
  RegisterClassW(&wc);
  UINT dpi = GetDpiForSystem();
  HWND hwnd = CreateWindowExW(0, L"CanvasLED", L"Canvas LED", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                              MulDiv(1280, dpi, 96), MulDiv(720, dpi, 96), NULL, NULL, hi, NULL);
  if (!hwnd) return 1;
  if (!tray) ShowWindow(hwnd, show);
  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
  if (G.net.s != INVALID_SOCKET) closesocket(G.net.s);
  WSACleanup();
  return 0;
}
SMALL_END
