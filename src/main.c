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

#define CW 320.0f           // canvas size in units; same space as SignalRGB so layouts import 1:1
#define CH 200.0f
#define PORT 6742
#define PROTO 4             // OpenRGB protocol we speak (layout of v5+ differs)
#define WM_NET (WM_APP + 1)
#define WM_FRAME (WM_APP + 2)
#define WM_TRAY (WM_APP + 3)     // tray icon callback
#define IDM_SHOW 1
#define IDM_EXIT 2
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif
#define MAX_SAVED 512
#define NFX 5

#define C_BG     0x0e1014u
#define C_PANEL  0x13161bu
#define C_RAISE  0x1d2128u
#define C_HOVER  0x181b21u
#define C_BORDER 0x242931u
#define C_TEXT   0xe8ebf0u
#define C_DIM    0x8a92a0u
#define C_ACCENT 0x6b8cffu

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
  int label_w;              // cached text width in px (0 = measure)
  uint32_t *lpx; RECT lr;   // label pixels captured after a full paint, replayed on animation frames
} Item;

// A component (fan, strip) occupying the next n LEDs of a zone, with its own LED shape: "zone key#k".
typedef struct { char key[256]; wchar_t name[96]; int n, w, h, tried; uint16_t *xy; } Shape;

typedef struct { int n; uint32_t off; } Ctrl;  // off: byte offset of its UPDATELEDS packet in frame

typedef struct {
  SOCKET s; int nctrl, nitems; Ctrl *ctrls; Item *items;
  uint8_t *frame, *prev; uint32_t frame_len;
} Net;

static const wchar_t *FX_NAME[NFX] = {L"Solid", L"Rainbow Wave", L"Side to Side", L"Breathing", L"Spectrum Cycle"};

static struct {
  HWND hwnd; float s; int W, H;
  HDC mdc; HBITMAP bmp; HFONT f_ui, f_small, f_title, f_cap;
  int effect, rainbow, fps; float speed, bright; uint32_t c1, c2; double t; LARGE_INTEGER qpf, last;
  Net net; int connecting, nctrl_seen, launched; DWORD last_try, last_send; unsigned tick;
  int sel, drag, slider, hover, list_first, full, tracking; float dox, doy;
  RECT top, panel, info, canvas, fxr[NFX], spd, brt, fpsr, sw1, sw2, rbw, list, rotbtn, hidebtn, minus, plus;
  int y_cap_fx, y_spd, y_brt, y_fps, y_col, y_cap_dev, row_h;
  struct { char key[256]; float x, y, sx, sy; int rot, hidden; } saved[MAX_SAVED]; int nsaved;
  Shape *shapes; int nshapes;
  int dirty; DWORD dirty_at; char sel_key[256]; volatile LONG frame_pending;
} G;

static uint32_t *P; static int PW, PH;   // back buffer pixels (0x00RRGGBB, top-down)
static int quitting;                     // set by the tray Exit item; otherwise closing the window only hides it

static int S(float v) { return (int)(v * G.s + 0.5f); }
static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
static int mini(int a, int b) { return a < b ? a : b; }
static int maxi(int a, int b) { return a > b ? a : b; }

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

// One function drives both the preview and the hardware: color at canvas point (u,v) in [0,1], time t.
static uint32_t fx(float u, float v, float t) {
  uint32_t a = G.rainbow ? hue(t * 0.05f) : G.c1;
  switch (G.effect) {
  case 0: return a;
  case 1: return hue(u * 0.85f + v * 0.15f - t * 0.25f);
  case 2: { float p = fabsf(fr(t * 0.2f) * 2.f - 1.f) * 1.1f - 0.05f;   // edge sweeps left<->right
            return mix(a, G.c2, clampf((p - u) / 0.04f + 0.5f, 0, 1)); }
  case 3: return dim(a, 0.5f - 0.5f * cosf(t * 2.2f));
  default: return hue(t * 0.08f);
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
static RECT item_px(const Item *it) {
  float w, h, ppu = (G.canvas.right - G.canvas.left) / CW; isize(it, &w, &h);
  RECT r = {G.canvas.left + lroundf(it->x * ppu), G.canvas.top + lroundf(it->y * ppu), 0, 0};
  r.right = r.left + maxi(lroundf(w * ppu), 4); r.bottom = r.top + maxi(lroundf(h * ppu), 4);
  return r;
}
static void default_scale(Item *it) {
  int big = maxi(it->gw, it->gh);
  it->sx = it->sy = big == 1 ? 10.f : fminf(5.f, 160.f / big);
}

// ---------------------------------------------------------------- persistence
// canvas-led.cfg, tab separated:  effect|speed|bright|c1|c2|rainbow <v>
//   item  <x> <y> <sx> <sy> <rot> [<hidden>] <key>   (hidden is absent in older files)
//   shape <key> <name> <w> <h> <x,y x,y ...>      (LED coords in physical order)
static int find_saved(const char *key) {
  for (int i = 0; i < G.nsaved; i++) if (!strcmp(G.saved[i].key, key)) return i;
  return -1;
}
static void remember_all(void) {
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; int i = find_saved(it->key);
    if (i < 0) { if (G.nsaved == MAX_SAVED) continue; i = G.nsaved++; strcpy(G.saved[i].key, it->key); }
    G.saved[i].x = it->x; G.saved[i].y = it->y; G.saved[i].sx = it->sx; G.saved[i].sy = it->sy; G.saved[i].rot = it->rot; G.saved[i].hidden = it->hidden;
  }
}
static void cfg_path(wchar_t *p, const wchar_t *name) {
  GetModuleFileNameW(NULL, p, MAX_PATH); wcscpy(wcsrchr(p, L'\\') + 1, name);
}
static void save_cfg(void) {
  wchar_t path[MAX_PATH + 32], tmp[MAX_PATH + 32];
  cfg_path(path, L"canvas-led.cfg"); cfg_path(tmp, L"canvas-led.cfg.tmp");
  remember_all();
  FILE *f = _wfopen(tmp, L"w"); if (!f) return;
  fprintf(f, "effect\t%d\nspeed\t%.3f\nbright\t%.3f\nc1\t%06x\nc2\t%06x\nrainbow\t%d\nfps\t%d\n", G.effect, G.speed, G.bright, G.c1, G.c2, G.rainbow, G.fps);
  for (int i = 0; i < G.nsaved; i++)
    fprintf(f, "item\t%.2f\t%.2f\t%.3f\t%.3f\t%d\t%d\t%s\n", G.saved[i].x, G.saved[i].y, G.saved[i].sx, G.saved[i].sy, G.saved[i].rot, G.saved[i].hidden, G.saved[i].key);
  for (int i = 0; i < G.nshapes; i++) {
    Shape *s = &G.shapes[i]; char nm[300];
    WideCharToMultiByte(CP_UTF8, 0, s->name, -1, nm, sizeof nm, NULL, NULL);
    fprintf(f, "shape\t%s\t%s\t%d\t%d\t", s->key, nm, s->w, s->h);
    for (int k = 0; k < s->n; k++) fprintf(f, "%d,%d%s", s->xy[2 * k], s->xy[2 * k + 1], k + 1 < s->n ? " " : "");
    fputc('\n', f);
  }
  // write-then-rename so a crash mid-save never corrupts the layout
  if (!fclose(f)) MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
  G.dirty = 0;
}
static void load_cfg(void) {
  wchar_t path[MAX_PATH + 32]; cfg_path(path, L"canvas-led.cfg");
  FILE *f = _wfopen(path, L"r"); if (!f) return;
  static char ln[16384]; char *v[8];
  while (fgets(ln, sizeof ln, f)) {
    ln[strcspn(ln, "\r\n")] = 0;
    int n = 0; for (char *p = strtok(ln, "\t"); p && n < 8; p = strtok(NULL, "\t")) v[n++] = p;
    if (n < 2) continue;
    if (!strcmp(v[0], "effect")) G.effect = mini(maxi(atoi(v[1]), 0), NFX - 1);
    else if (!strcmp(v[0], "speed")) G.speed = clampf((float)atof(v[1]), 0.1f, 3.f);
    else if (!strcmp(v[0], "bright")) G.bright = clampf((float)atof(v[1]), 0, 1);
    else if (!strcmp(v[0], "c1")) G.c1 = strtoul(v[1], NULL, 16) & 0xffffff;
    else if (!strcmp(v[0], "c2")) G.c2 = strtoul(v[1], NULL, 16) & 0xffffff;
    else if (!strcmp(v[0], "rainbow")) G.rainbow = atoi(v[1]) != 0;
    else if (!strcmp(v[0], "fps")) G.fps = maxi(10, mini(atoi(v[1]), 144));
    else if (!strcmp(v[0], "item") && (n == 7 || n == 8) && G.nsaved < MAX_SAVED) {
      typeof(G.saved[0]) *s = &G.saved[G.nsaved++];
      s->x = (float)atof(v[1]); s->y = (float)atof(v[2]); s->sx = clampf((float)atof(v[3]), 0.2f, 60.f);
      s->sy = clampf((float)atof(v[4]), 0.2f, 60.f); s->rot = atoi(v[5]) & 3; s->hidden = n == 8 && atoi(v[6]); snprintf(s->key, sizeof s->key, "%s", v[n - 1]);
    } else if (!strcmp(v[0], "shape") && n == 6) {
      Shape *sh = realloc(G.shapes, (G.nshapes + 1) * sizeof(Shape)); if (!sh) break;
      G.shapes = sh; sh = &sh[G.nshapes]; memset(sh, 0, sizeof *sh);
      snprintf(sh->key, sizeof sh->key, "%s", v[1]); MultiByteToWideChar(CP_UTF8, 0, v[2], -1, sh->name, 96);
      sh->w = mini(maxi(atoi(v[3]), 1), 4096); sh->h = mini(maxi(atoi(v[4]), 1), 4096);
      sh->xy = malloc(4 * 1024 + 4);
      for (char *p = v[5]; sh->xy && *p && sh->n < 1024;) {
        int x, y, used; if (sscanf(p, "%d,%d%n", &x, &y, &used) != 2) break;
        sh->xy[2 * sh->n] = (uint16_t)mini(maxi(x, 0), sh->w - 1); sh->xy[2 * sh->n + 1] = (uint16_t)mini(maxi(y, 0), sh->h - 1);
        sh->n++; p += used; while (*p == ' ') p++;
      }
      if (sh->n) G.nshapes++; else free(sh->xy);
    }
  }
  fclose(f);
}
static void mark_dirty(void) { G.dirty = 1; G.dirty_at = GetTickCount(); }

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
static uint8_t *recv_pkt(SOCKET s, uint32_t want, uint32_t *len) {  // skips unrelated packets
  for (;;) {
    uint8_t h[16]; uint32_t id, n;
    if (!recv_all(s, h, 16) || memcmp(h, "ORGB", 4)) return NULL;
    memcpy(&id, h + 8, 4); memcpy(&n, h + 12, 4);
    if (n > (16u << 20)) return NULL;
    uint8_t *b = malloc(n + 1);
    if (!b || (n && !recv_all(s, b, n))) { free(b); return NULL; }
    if (id == want) { *len = n; return b; }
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
  *items = a; memset(&a[*n], 0, sizeof(Item)); return &a[(*n)++];
}
static void add_item(Net *n, int ctrl, const char *dev, const char *loc, const char *zone, int nzones, int zi, int led0,
                     uint32_t cnt, uint32_t lmin, uint32_t lmax, int type, uint32_t mh, uint32_t mw, const uint8_t *map) {
  Item *it = push_item(&n->items, &n->nitems); if (!it) return;
  snprintf(it->key, sizeof it->key, "%s|%s|%s", dev, loc, zone);
  char nm[120]; if (nzones > 1) snprintf(nm, sizeof nm, "%s: %s", dev, zone); else snprintf(nm, sizeof nm, "%s", dev);
  MultiByteToWideChar(CP_UTF8, 0, nm, -1, it->name, 128);
  it->ctrl = ctrl; it->zone = zi; it->led0 = led0; it->n = (int)cnt; it->lmin = (int)lmin; it->lmax = (int)lmax;
  it->gx = calloc(cnt + 1, 2); it->gy = calloc(cnt + 1, 2); it->col = calloc(cnt + 1, 4);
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

// Parses one REQUEST_CONTROLLER_DATA reply, appends its zones as items, and switches the device to Direct mode.
static int parse_ctrl(Net *n, SOCKET s, int idx, const uint8_t *b, uint32_t len, uint32_t proto) {
  Rd r = {b, len, 0, 0}; char name[128], loc[128], tmp[256], zn[128];
  rd32(&r); rd32(&r);                                   // data_size, device type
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
    if (r.bad || cnt > 65535) break;
    if (cnt || lmax > lmin) add_item(n, idx, name, loc, zn, nz, z, led0, cnt, lmin, lmax, type, mh, mw, map);
    led0 += (int)cnt;
  }
  uint16_t nl = rd16(&r);
  for (int k = 0; k < nl && !r.bad; k++) { rdstr(&r, tmp, sizeof tmp); skip(&r, 4); }
  int ncol = rd16(&r);
  if (r.bad || led0 != ncol) {                         // malformed: drop this controller's items
    for (int k = first; k < n->nitems; k++) { free(n->items[k].gx); free(n->items[k].gy); free(n->items[k].col); }
    n->nitems = first; return 0;
  }
  send_pkt(s, idx, 1100, NULL, 0);                      // SETCUSTOMMODE
  if (direct >= 0) {                                    // UPDATEMODE: 0.9 doesn't apply SETCUSTOMMODE on its own
    uint32_t ml = d1 - d0, ds = 8 + ml; uint8_t *p = malloc(ds);
    if (p) { memcpy(p, &ds, 4); memcpy(p + 4, &direct, 4); memcpy(p + 8, b + d0, ml); send_pkt(s, idx, 1101, p, ds); free(p); }
  }
  return ncol;
}

static void free_net(Net *n) {
  for (int k = 0; k < n->nitems; k++) { free(n->items[k].gx); free(n->items[k].gy); free(n->items[k].col); free(n->items[k].lpx); }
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
  if ((b = recv_pkt(s, 40, &len)) && len >= 4) { uint32_t sv; memcpy(&sv, b, 4); if (sv < proto) proto = sv; } else proto = 0;
  free(b);
  send_pkt(s, 0, 50, "Canvas LED", 11);
  send_pkt(s, 0, 0, NULL, 0);
  if (!(b = recv_pkt(s, 0, &len)) || len < 4) { free(b); goto fail; }
  memcpy(&cnt, b, 4); free(b);
  if (cnt > 256) goto fail;
  n->nctrl = (int)cnt; n->ctrls = calloc(cnt + 1, sizeof(Ctrl));
  if (!n->ctrls) goto fail;
  for (uint32_t i = 0; i < cnt; i++) {
    if (!send_pkt(s, i, 1, &proto, proto ? 4 : 0) || !(b = recv_pkt(s, 1, &len))) goto fail;
    n->ctrls[i].n = parse_ctrl(n, s, (int)i, b, len, proto); free(b);
  }
  // Prebuild one buffer holding an UPDATELEDS packet per controller: each frame is a single send().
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
      int32_t v[2] = {it.zone, maxi(it.lmin, mini(it.lmax, sum))};   // capped retries: a server that clamps must not loop us
      G.shapes[first].tried++; resized |= send_pkt(n->s, (uint32_t)it.ctrl, 1000, v, 8);
    }
    for (int s = first < 0 ? G.nshapes : first; s < G.nshapes && off < it.n; s++) {
      Shape *sh = &G.shapes[s]; if (strncmp(sh->key, pre, pl)) continue;
      int c = mini(sh->n, it.n - off); Item *ni = push_item(&out, &nout); if (!ni) break;
      strcpy(ni->key, sh->key); wcscpy(ni->name, sh->name);
      ni->ctrl = it.ctrl; ni->zone = it.zone; ni->led0 = it.led0 + off; ni->n = c; ni->gw = sh->w; ni->gh = sh->h;
      ni->gx = malloc(2 * c + 2); ni->gy = malloc(2 * c + 2); ni->col = calloc(c + 1, 4);
      for (int i = 0; i < c && ni->gx && ni->gy; i++) { ni->gx[i] = sh->xy[2 * i]; ni->gy[i] = sh->xy[2 * i + 1]; }
      default_scale(ni); off += c;
    }
    if (first >= 0 && off >= it.n && (it.n || sum)) { free(it.gx); free(it.gy); free(it.col); continue; }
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
  G.sel = -1; G.drag = 0; G.list_first = 0;
  float fx_ = 4, fy = 8, rowh = 0;   // flow-place items that have no saved position
  for (int k = 0; k < G.net.nitems; k++) if (find_saved(G.net.items[k].key) >= 0) { fy = CH - 24; break; }
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; int i = find_saved(it->key);
    if (!strcmp(it->key, G.sel_key)) G.sel = k;
    if (i >= 0) { it->x = G.saved[i].x; it->y = G.saved[i].y; it->sx = G.saved[i].sx; it->sy = G.saved[i].sy; it->rot = G.saved[i].rot; it->hidden = G.saved[i].hidden; }
    else {
      float w, h; isize(it, &w, &h);
      if (fx_ + w > CW - 4) { fx_ = 4; fy += rowh + 14; rowh = 0; }
      it->x = fx_; it->y = fy; fx_ += w + 8; rowh = fmaxf(rowh, h);
    }
    clamp_item(it);
  }
  G.full = 1;
}
static void resize_zone(Item *it, int delta) {  // ARGB strip length lives in OpenRGB; re-enumerate after
  if (G.net.s == INVALID_SOCKET || it->lmax <= it->lmin) return;
  int32_t v[2] = {it->zone, maxi(it->lmin, mini(it->lmax, it->n + delta))};
  if (v[1] == it->n) return;
  strcpy(G.sel_key, it->key);
  send_pkt(G.net.s, (uint32_t)it->ctrl, 1000, v, 8);
  reconnect_now();
}
static void launch_openrgb(void) {  // once per session: start an installed OpenRGB as a headless SDK server
  if (G.launched) return;
  G.launched = 1;
  // Program Files from HKLM (admin-writable only), never %ProgramFiles%: the caller controls our environment and this runs elevated
  wchar_t exe[MAX_PATH + 32]; DWORD sz = MAX_PATH * sizeof(wchar_t);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion", L"ProgramFilesDir", RRF_RT_REG_SZ, NULL, exe, &sz)) return;
  wcscat(exe, L"\\OpenRGB\\OpenRGB.exe");
  if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return;
  // elevated: RAM and other SMBus devices are only visible to an admin OpenRGB (one UAC prompt)
  ShellExecuteW(G.hwnd, L"runas", exe, L"--server --noautoconnect", NULL, SW_SHOWMINNOACTIVE);
}

// Evaluate the effect at every LED and write the frame; send to OpenRGB if anything changed.
static void tick_leds(void) {
  Net *n = &G.net;
  for (int k = 0; k < n->nitems; k++) {
    Item *it = &n->items[k];
    uint8_t *p = n->frame ? n->frame + n->ctrls[it->ctrl].off + 22 + 4u * it->led0 : NULL;
    for (int i = 0; i < it->n; i++) {
      float x, y; led_pos(it, i, &x, &y);
      uint32_t c = it->hidden ? 0 : dim(fx(clampf(x / CW, 0, 1), clampf(y / CH, 0, 1), (float)G.t), G.bright);
      it->col[i] = c;
      if (p) { p[4 * i] = c >> 16; p[4 * i + 1] = c >> 8 & 255; p[4 * i + 2] = c & 255; p[4 * i + 3] = 0; }
    }
  }
  if (n->s == INVALID_SOCKET || !n->frame_len) return;
  u_long avail = 0;  // the server only talks unprompted for DEVICE_LIST_UPDATED: re-enumerate
  if (!ioctlsocket(n->s, FIONREAD, &avail) && avail) { reconnect_now(); return; }
  DWORD now = GetTickCount();
  if (memcmp(n->frame, n->prev, n->frame_len) || now - G.last_send > 1000) {
    if (!send_all(n->s, n->frame, (int)n->frame_len)) { net_close(); return; }
    memcpy(n->prev, n->frame, n->frame_len); G.last_send = now;
  }
}

// ---------------------------------------------------------------- pixel drawing
static void fill(int x, int y, int w, int h, uint32_t c) {
  int x0 = maxi(x, 0), y0 = maxi(y, 0), x1 = mini(x + w, PW), y1 = mini(y + h, PH);
  for (int j = y0; j < y1; j++) { uint32_t *r = P + j * PW; for (int i = x0; i < x1; i++) r[i] = c; }
}
static void blend(int x, int y, int w, int h, uint32_t c, int a) {  // a: 0..256
  int x0 = maxi(x, 0), y0 = maxi(y, 0), x1 = mini(x + w, PW), y1 = mini(y + h, PH);
  for (int j = y0; j < y1; j++) { uint32_t *r = P + j * PW; for (int i = x0; i < x1; i++) r[i] = lerp8(c, r[i], (uint32_t)a); }
}
static void frame_rect(int x, int y, int w, int h, int t, uint32_t c) {
  fill(x, y, w, t, c); fill(x, y + h - t, w, t, c); fill(x, y, t, h, c); fill(x + w - t, y, t, h, c);
}
static void rrect(int x, int y, int w, int h, int r, uint32_t c) {  // rounded rect, antialiased corners
  r = mini(r, mini(w, h) / 2);
  for (int j = 0; j < h; j++) {
    float in = 0;
    if (j < r || j >= h - r) { float dy = j < r ? r - j - .5f : j - (h - r) + .5f; in = r - sqrtf(fmaxf(0, r * r - dy * dy)); }
    int ii = (int)in; float cov = 1.f - (in - ii);
    fill(x + ii + 1, y + j, w - 2 * ii - 2, 1, c);
    blend(x + ii, y + j, 1, 1, c, (int)(cov * 256)); blend(x + w - 1 - ii, y + j, 1, 1, c, (int)(cov * 256));
  }
}
static void txt(HFONT f, uint32_t c, int x, int y, int w, int h, const wchar_t *s, UINT fl) {
  SelectObject(G.mdc, f); SetTextColor(G.mdc, cref(c));
  RECT r = {x, y, x + w, y + h}; DrawTextW(G.mdc, s, -1, &r, fl | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
}
static int rw(RECT r) { return r.right - r.left; }
static int rh(RECT r) { return r.bottom - r.top; }

// ---------------------------------------------------------------- layout & painting
static void layout(void) {
  int W = G.W, H = G.H;
  SetRect(&G.top, 0, 0, W, S(52));
  SetRect(&G.panel, W - S(296), G.top.bottom, W, H);
  SetRect(&G.info, 0, H - S(52), G.panel.left, H);
  RECT a = {S(24), G.top.bottom + S(20), G.panel.left - S(24), G.info.top};
  int aw = maxi(rw(a), 16), ah = maxi(rh(a), 10), cw = aw, ch = (int)(aw * CH / CW);
  if (ch > ah) { ch = ah; cw = (int)(ah * CW / CH); }
  SetRect(&G.canvas, a.left + (aw - cw) / 2, a.top + (ah - ch) / 2, 0, 0);
  G.canvas.right = G.canvas.left + cw; G.canvas.bottom = G.canvas.top + ch;
  int x = G.panel.left + S(20), w = G.panel.right - S(20) - x, y = G.panel.top + S(18);
  G.y_cap_fx = y; y += S(26);
  for (int i = 0; i < NFX; i++) { SetRect(&G.fxr[i], x, y, x + w, y + S(34)); y += S(36); }
  y += S(16); G.y_spd = y; y += S(24); SetRect(&G.spd, x, y, x + w, y + S(18)); y += S(26);
  G.y_brt = y; y += S(24); SetRect(&G.brt, x, y, x + w, y + S(18)); y += S(26);
  G.y_fps = y; y += S(24); SetRect(&G.fpsr, x, y, x + w, y + S(18)); y += S(26);
  G.y_col = y; y += S(26); SetRect(&G.sw1, x, y, x + S(56), y + S(28)); SetRect(&G.sw2, x + S(64), y, x + S(120), y + S(28));
  SetRect(&G.rbw, x + S(128), y, x + w, y + S(28));
  y += S(28) + S(26); G.y_cap_dev = y; y += S(26);
  SetRect(&G.list, x - S(8), y, x + w + S(8), H - S(12)); G.row_h = S(32);
  int by = G.info.top + S(12), bh = G.info.bottom - S(12);
  SetRect(&G.rotbtn, G.info.right - S(24) - S(84), by, G.info.right - S(24), bh);
  SetRect(&G.hidebtn, G.rotbtn.left - S(8) - S(72), by, G.rotbtn.left - S(8), bh);
  SetRect(&G.plus, G.hidebtn.left - S(8) - S(32), by, G.hidebtn.left - S(8), bh);
  SetRect(&G.minus, G.plus.left - S(4) - S(32), by, G.plus.left - S(4), bh);
  G.full = 1;
}
static int list_rows(void) { return maxi(rh(G.list) / G.row_h, 1); }
static int resizable(void) { return G.sel >= 0 && G.net.items[G.sel].lmax > G.net.items[G.sel].lmin; }
static RECT handle_px(RECT r) {  // grab area of the resize corner; never more than the item's bottom-right quarter
  return (RECT){maxi(r.left + rw(r) / 2, r.right - S(12)), maxi(r.top + rh(r) / 2, r.bottom - S(12)), r.right + S(6), r.bottom + S(6)};
}

static RECT label_rect(Item *it, RECT r) {  // name chip above the item (below it when upside down)
  RECT c = G.canvas;
  if (!it->label_w) { SIZE sz; SelectObject(G.mdc, G.f_small); GetTextExtentPoint32W(G.mdc, it->name, (int)wcslen(it->name), &sz); it->label_w = sz.cx + S(12); }
  int lw = mini(it->label_w, maxi(rw(r), S(44))), lh = S(18), lx = maxi(c.left, mini(r.left, c.right - lw));
  int ly = it->rot == 2 ? r.bottom + S(2) : r.top - lh - S(2);
  if (ly < c.top) ly = r.top + S(2);
  if (ly + lh > c.bottom) ly = r.bottom - lh - S(2);
  return (RECT){lx, ly, lx + lw, ly + lh};
}
static void paint_canvas(void) {
  RECT c = G.canvas; int cw = rw(c), ch = rh(c); float ppu = cw / CW, t = (float)G.t, k = G.bright * 0.42f;
  // Preview: the same effect function sampled every 4 px, lerped across, rows copied down; dimmed so LEDs stand out.
  for (int y = 0; y < ch; y += 4) {
    float v = (y + 2.f) / ch; uint32_t *r0 = P + (c.top + y) * PW + c.left, a = dim(fx(0, v, t), k);
    for (int x = 0; x < cw; x += 4) {
      uint32_t b = dim(fx(fminf((x + 4.f) / cw, 1.f), v, t), k);
      for (int i = 0; i < 4 && x + i < cw; i++) r0[x + i] = lerp8(a, b, 256 - 64 * i);
      a = b;
    }
    for (int j = 1; j < 4 && y + j < ch; j++) memcpy(r0 + j * PW, r0, cw * 4u);
  }
  for (int i = 20; i < CW; i += 20) blend(c.left + (int)(i * ppu), c.top, 1, ch, 0xffffff, 12);
  for (int j = 20; j < CH; j += 20) blend(c.left, c.top + (int)(j * ppu), cw, 1, 0xffffff, 12);
  for (int k2 = 0; k2 < G.net.nitems; k2++) {
    Item *it = &G.net.items[k2]; RECT r = item_px(it); int sel = k2 == G.sel;
    if (it->hidden) continue;
    blend(r.left, r.top, rw(r), rh(r), 0, 150);
    frame_rect(r.left, r.top, rw(r), rh(r), sel ? S(2) : 1, sel ? C_ACCENT : 0x3b424d);
    int d = maxi(2, (int)(fminf(it->sx, it->sy) * ppu * 0.7f));
    for (int i = 0; i < it->n; i++) {
      float x, y; led_pos(it, i, &x, &y);
      int px = c.left + (int)(x * ppu) - d / 2, py = c.top + (int)(y * ppu) - d / 2;
      if (d >= 8) rrect(px, py, d, d, d / 4, it->col[i]); else fill(px, py, d, d, it->col[i]);
    }
    RECT l = label_rect(it, r);
    rrect(l.left, l.top, rw(l), rh(l), S(4), sel ? C_ACCENT : 0x262b33);
    if (sel) { int hs = mini(S(10), mini(rw(r), rh(r))); fill(r.right - hs, r.bottom - hs, hs, hs, C_ACCENT); fill(r.right - hs + 2, r.bottom - hs + 2, hs - 4, hs - 4, 0xffffff); }
  }
  frame_rect(c.left - 1, c.top - 1, cw + 2, ch + 2, 1, C_BORDER);
}
static void paint_canvas_text(void) {
  RECT c = G.canvas;
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; RECT l = label_rect(it, item_px(it));
    if (it->hidden) continue;
    txt(G.f_small, k == G.sel ? 0xffffff : C_TEXT, l.left + S(6), l.top, rw(l) - S(12), rh(l), it->name, DT_END_ELLIPSIS);
  }
  if (!G.net.nitems)
    txt(G.f_ui, C_DIM, c.left, c.top, rw(c), rh(c),
        G.connecting || G.net.s != INVALID_SOCKET ? L"Looking for devices\x2026" : L"Start OpenRGB with its SDK server enabled (port 6742) and devices appear here", DT_CENTER);
}

// Labels never change between full repaints, so animation frames copy their pixels back instead of re-running GDI text.
static void cache_labels(void) {
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; RECT l = label_rect(it, item_px(it)); int w = rw(l), h = rh(l);
    free(it->lpx); it->lpx = NULL;
    if (it->hidden || l.left < 0 || l.top < 0 || l.right > PW || l.bottom > PH || !(it->lpx = malloc(4u * w * h))) continue;
    for (int y = 0; y < h; y++) memcpy(it->lpx + y * w, P + (l.top + y) * PW + l.left, 4u * w);
    it->lr = l;
  }
}
static void restore_labels(void) {
  if (!G.net.nitems) { paint_canvas_text(); return; }
  for (int k = 0; k < G.net.nitems; k++) {
    Item *it = &G.net.items[k]; RECT l = it->lr; int w = rw(l);
    if (it->lpx) for (int y = l.top; y < l.bottom; y++) memcpy(P + y * PW + l.left, it->lpx + (y - l.top) * w, 4u * w);
  }
}

static void slider(RECT r, float k, int hot) {
  int cy = (r.top + r.bottom) / 2, w = rw(r), kx = r.left + (int)(w * k), d = S(hot ? 16 : 14);
  rrect(r.left, cy - S(2), w, S(4), S(2), C_RAISE);
  rrect(r.left, cy - S(2), maxi(kx - r.left, S(4)), S(4), S(2), C_ACCENT);
  rrect(kx - d / 2, cy - d / 2, d, d, d / 2, C_TEXT);
}
static void button(RECT r, int hot, int on) { rrect(r.left, r.top, rw(r), rh(r), S(6), on ? 0x283350 : hot ? 0x22272f : C_HOVER); }

static void paint_all(void) {
  fill(0, 0, PW, PH, C_BG);
  fill(0, G.top.bottom - 1, PW, 1, C_BORDER);
  uint32_t logo[4] = {0xff4d6d, 0x6b8cff, 0x3ddc97, 0xffc14d};   // 2x2 "LED" mark
  for (int i = 0; i < 4; i++) rrect(S(20) + (i & 1) * S(10), S(16) + (i >> 1) * S(10), S(8), S(8), S(2), logo[i]);
  int on = G.net.s != INVALID_SOCKET;
  rrect(G.panel.left - S(22), S(22), S(8), S(8), S(4), on ? 0x3ddc84 : G.connecting ? 0xffb020 : 0xff5c5c);
  fill(G.panel.left, G.panel.top, rw(G.panel), rh(G.panel), C_PANEL);
  fill(G.panel.left, G.panel.top, 1, rh(G.panel), C_BORDER);
  for (int i = 0; i < NFX; i++) {
    RECT r = G.fxr[i];
    if (i == G.effect) { rrect(r.left, r.top, rw(r), rh(r), S(6), C_RAISE); rrect(r.left + S(6), r.top + S(9), S(3), rh(r) - S(18), S(1), C_ACCENT); }
    else if (G.hover == 100 + i) rrect(r.left, r.top, rw(r), rh(r), S(6), C_HOVER);
  }
  slider(G.spd, (G.speed - 0.1f) / 2.9f, G.hover == 200 || G.slider == 200);
  slider(G.brt, G.bright, G.hover == 201 || G.slider == 201);
  slider(G.fpsr, (G.fps - 10) / 134.f, G.hover == 203 || G.slider == 203);
  RECT sw[2] = {G.sw1, G.sw2}; uint32_t sc[2] = {G.c1, G.c2};
  for (int i = 0; i < 2; i++) {
    RECT r = sw[i]; rrect(r.left, r.top, rw(r), rh(r), S(6), G.hover == 300 + i ? 0x59606c : C_BORDER);
    rrect(r.left + S(2), r.top + S(2), rw(r) - S(4), rh(r) - S(4), S(5), sc[i]);
  }
  if (G.rainbow)   // color 1 is replaced by a cycling hue: show it as a spectrum
    for (int x = S(4); x < rw(G.sw1) - S(4); x++) fill(G.sw1.left + x, G.sw1.top + S(4), 1, rh(G.sw1) - S(8), hue((float)x / rw(G.sw1)));
  button(G.rbw, G.hover == 302, G.rainbow);
  for (int r = 0; r < list_rows() && G.list_first + r < G.net.nitems; r++) {
    int i = G.list_first + r, y = G.list.top + r * G.row_h; Item *it = &G.net.items[i];
    if (i == G.sel) { rrect(G.list.left, y, rw(G.list), G.row_h - S(2), S(6), C_RAISE); rrect(G.list.left + S(6), y + S(9), S(3), G.row_h - S(20), S(1), C_ACCENT); }
    else if (G.hover == 1000 + i) rrect(G.list.left, y, rw(G.list), G.row_h - S(2), S(6), C_HOVER);
    rrect(G.list.left + S(16), y + (G.row_h - S(2)) / 2 - S(4), S(8), S(8), S(4), it->n && !it->hidden ? it->col[0] : 0x3b424d);
  }
  if (G.sel >= 0) {
    button(G.rotbtn, G.hover == 400, 0);
    button(G.hidebtn, G.hover == 403, 0);
    if (resizable()) { button(G.minus, G.hover == 401, 0); button(G.plus, G.hover == 402, 0); }
  }
  paint_canvas();
  // ---- text (GDI) after all pixel work
  txt(G.f_title, C_TEXT, S(50), 0, S(200), G.top.bottom, L"Canvas LED", 0);
  wchar_t b[160];
  if (on) swprintf(b, 160, L"OpenRGB \x00b7 %d device%ls", G.nctrl_seen, G.nctrl_seen == 1 ? L"" : L"s");
  else swprintf(b, 160, G.connecting ? L"Connecting to OpenRGB\x2026" : L"OpenRGB offline \x00b7 retrying");
  txt(G.f_ui, C_DIM, S(240), 0, G.panel.left - S(30) - S(240), G.top.bottom, b, DT_RIGHT);
  txt(G.f_cap, C_DIM, G.fxr[0].left, G.y_cap_fx, S(200), S(20), L"EFFECT", 0);
  for (int i = 0; i < NFX; i++) txt(G.f_ui, i == G.effect ? C_TEXT : 0xb4bac5, G.fxr[i].left + S(18), G.fxr[i].top, rw(G.fxr[i]), rh(G.fxr[i]), FX_NAME[i], 0);
  txt(G.f_ui, C_TEXT, G.spd.left, G.y_spd, S(120), S(20), L"Speed", 0);
  swprintf(b, 160, L"%.1f\x00d7", G.speed); txt(G.f_ui, C_DIM, G.spd.left, G.y_spd, rw(G.spd), S(20), b, DT_RIGHT);
  txt(G.f_ui, C_TEXT, G.brt.left, G.y_brt, S(120), S(20), L"Brightness", 0);
  swprintf(b, 160, L"%d%%", (int)(G.bright * 100 + .5f)); txt(G.f_ui, C_DIM, G.brt.left, G.y_brt, rw(G.brt), S(20), b, DT_RIGHT);
  txt(G.f_ui, C_TEXT, G.fpsr.left, G.y_fps, S(120), S(20), L"Frame rate", 0);
  swprintf(b, 160, L"%d fps", G.fps); txt(G.f_ui, C_DIM, G.fpsr.left, G.y_fps, rw(G.fpsr), S(20), b, DT_RIGHT);
  txt(G.f_ui, C_TEXT, G.sw1.left, G.y_col, S(120), S(20), L"Colors", 0);
  txt(G.f_small, G.rainbow ? C_TEXT : C_DIM, G.rbw.left, G.rbw.top, rw(G.rbw), rh(G.rbw), L"Rainbow", DT_CENTER);
  swprintf(b, 160, L"DEVICES  %d", G.net.nitems); txt(G.f_cap, C_DIM, G.fxr[0].left, G.y_cap_dev, S(200), S(20), b, 0);
  for (int r = 0; r < list_rows() && G.list_first + r < G.net.nitems; r++) {
    int i = G.list_first + r, y = G.list.top + r * G.row_h; Item *it = &G.net.items[i];
    if (it->hidden) wcscpy(b, L"hidden"); else swprintf(b, 160, L"%d", it->n);
    txt(G.f_small, C_DIM, G.list.left, y, rw(G.list) - S(12), G.row_h - S(2), b, DT_RIGHT);
    txt(G.f_ui, it->hidden ? C_DIM : i == G.sel ? C_TEXT : 0xc4c9d2, G.list.left + S(32), y, rw(G.list) - S(84), G.row_h - S(2), it->name, DT_END_ELLIPSIS);
  }
  if (G.list_first + list_rows() < G.net.nitems)
    txt(G.f_small, C_DIM, G.list.left, G.list.bottom - S(4), rw(G.list), S(14), L"scroll for more", DT_CENTER);
  if (G.sel >= 0) {
    Item *it = &G.net.items[G.sel];
    int tx = G.canvas.left, tw = (resizable() ? G.minus.left : G.hidebtn.left) - S(16) - tx;
    swprintf(b, 160, L"%d LEDs \x00b7 scale %.1f \x00d7 %.1f \x00b7 %d\x00b0", it->n, it->sx, it->sy, it->rot * 90);
    txt(G.f_title, C_TEXT, tx, G.info.top, tw, rh(G.info) / 2 + S(4), it->name, DT_END_ELLIPSIS | DT_BOTTOM);
    txt(G.f_small, C_DIM, tx, G.info.top + rh(G.info) / 2 + S(2), tw, S(16), b, 0);
    txt(G.f_ui, C_TEXT, G.rotbtn.left, G.rotbtn.top, rw(G.rotbtn), rh(G.rotbtn), L"Rotate", DT_CENTER);
    txt(G.f_ui, C_TEXT, G.hidebtn.left, G.hidebtn.top, rw(G.hidebtn), rh(G.hidebtn), it->hidden ? L"Show" : L"Hide", DT_CENTER);
    if (resizable()) {
      txt(G.f_title, C_TEXT, G.minus.left, G.minus.top, rw(G.minus), rh(G.minus), L"\x2212", DT_CENTER);
      txt(G.f_title, C_TEXT, G.plus.left, G.plus.top, rw(G.plus), rh(G.plus), L"+", DT_CENTER);
    }
  } else
    txt(G.f_small, C_DIM, G.canvas.left, G.info.top, rw(G.canvas), rh(G.info),
        L"Drag to move \x00b7 Drag corner or scroll to resize \x00b7 R rotates \x00b7 H hides \x00b7 Arrows nudge \x00b7 +/\x2212 strip length", 0);
  paint_canvas_text();
}

// ---------------------------------------------------------------- input
static int hit(int x, int y) {
  POINT p = {x, y};
  for (int i = 0; i < NFX; i++) if (PtInRect(&G.fxr[i], p)) return 100 + i;
  RECT s1 = G.spd, s2 = G.brt, s3 = G.fpsr; InflateRect(&s1, S(8), S(6)); InflateRect(&s2, S(8), S(6)); InflateRect(&s3, S(8), S(6));
  if (PtInRect(&s1, p)) return 200;
  if (PtInRect(&s2, p)) return 201;
  if (PtInRect(&s3, p)) return 203;
  if (PtInRect(&G.sw1, p)) return 300;
  if (PtInRect(&G.sw2, p)) return 301;
  if (PtInRect(&G.rbw, p)) return 302;
  if (G.sel >= 0 && PtInRect(&G.rotbtn, p)) return 400;
  if (G.sel >= 0 && PtInRect(&G.hidebtn, p)) return 403;
  if (resizable() && PtInRect(&G.minus, p)) return 401;
  if (resizable() && PtInRect(&G.plus, p)) return 402;
  if (PtInRect(&G.list, p)) { int i = G.list_first + (y - G.list.top) / G.row_h; return i < G.net.nitems ? 1000 + i : 0; }
  if (G.sel >= 0 && !G.net.items[G.sel].hidden) { RECT hr = handle_px(item_px(&G.net.items[G.sel])); if (PtInRect(&hr, p)) return 500; }
  for (int k = G.net.nitems - 1; k >= 0; k--) { RECT r = item_px(&G.net.items[k]); if (!G.net.items[k].hidden && PtInRect(&r, p)) return 2000 + k; }
  return PtInRect(&G.canvas, p) ? 1 : 0;
}
static void redraw(void) { G.full = 1; InvalidateRect(G.hwnd, NULL, FALSE); }
static void set_slider(int id, int x) {
  RECT r = id == 200 ? G.spd : id == 201 ? G.brt : G.fpsr; float k = clampf((float)(x - r.left) / rw(r), 0, 1);
  if (id == 200) G.speed = 0.1f + 2.9f * k; else if (id == 201) G.bright = k; else G.fps = 10 + (int)(134 * k + .5f);
  mark_dirty();
}
static void pick_color(uint32_t *c) {
  static COLORREF cust[16];
  CHOOSECOLORW cc = {sizeof cc}; cc.hwndOwner = G.hwnd; cc.rgbResult = cref(*c); cc.lpCustColors = cust; cc.Flags = CC_FULLOPEN | CC_RGBINIT;
  if (ChooseColorW(&cc)) { *c = RGB3(GetRValue(cc.rgbResult), GetGValue(cc.rgbResult), GetBValue(cc.rgbResult)); mark_dirty(); }
}
static void transform(Item *it, int rot, float k) {  // rotate/scale about the item's center
  float w0, h0, w1, h1; isize(it, &w0, &h0);
  it->rot = (it->rot + rot) & 3; it->sx = clampf(it->sx * k, 0.2f, 60.f); it->sy = clampf(it->sy * k, 0.2f, 60.f);
  isize(it, &w1, &h1); it->x += (w0 - w1) / 2; it->y += (h0 - h1) / 2;
  clamp_item(it); mark_dirty();
}
static void make_fonts(void) {
  HFONT *f[4] = {&G.f_ui, &G.f_small, &G.f_title, &G.f_cap};
  for (int i = 0; i < 4; i++) if (*f[i]) DeleteObject(*f[i]);
  for (int k = 0; k < G.net.nitems; k++) G.net.items[k].label_w = 0;
  G.f_ui = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  G.f_small = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  G.f_title = CreateFontW(-S(15), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  G.f_cap = CreateFontW(-S(11), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}
static void make_buffer(int w, int h) {
  BITMAPINFO bi = {0}; void *bits;
  bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
  HBITMAP nb = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0); if (!nb) return;
  SelectObject(G.mdc, nb); if (G.bmp) DeleteObject(G.bmp);
  G.bmp = nb; P = bits; PW = w; PH = h; G.W = w; G.H = h;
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

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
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
    G.mdc = CreateCompatibleDC(NULL); SetBkMode(G.mdc, TRANSPARENT);
    make_fonts();
    NOTIFYICONDATAW nid = {sizeof nid, hwnd, 1, NIF_ICON | NIF_MESSAGE | NIF_TIP, WM_TRAY, LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1))};
    wcscpy(nid.szTip, L"Canvas LED"); Shell_NotifyIconW(NIM_ADD, &nid);   // shortcut: tray icon is not re-added if Explorer restarts
    HANDLE th = CreateThread(NULL, 0, pace_thread, hwnd, 0, NULL);
    if (th) { SetThreadPriority(th, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(th); }
    return 0;
  }
  case WM_SIZE:
    if (LOWORD(lp) && HIWORD(lp)) { make_buffer(LOWORD(lp), HIWORD(lp)); layout(); }
    return 0;
  case WM_DPICHANGED: {
    RECT *r = (RECT *)lp; G.s = HIWORD(wp) / 96.f; make_fonts();
    SetWindowPos(hwnd, NULL, r->left, r->top, rw(*r), rh(*r), SWP_NOZORDER | SWP_NOACTIVATE);
    layout(); redraw(); return 0;
  }
  case WM_GETMINMAXINFO: ((MINMAXINFO *)lp)->ptMinTrackSize = (POINT){S(860), S(560)}; return 0;
  case WM_ERASEBKGND: return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
    if (P) {
      GdiFlush();
      if (G.full) { paint_all(); GdiFlush(); cache_labels(); G.full = 0; }
      else { paint_canvas(); restore_labels(); }
      GdiFlush();
      BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, rw(ps.rcPaint), rh(ps.rcPaint), G.mdc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
    }
    EndPaint(hwnd, &ps); return 0;
  }
  case WM_FRAME: {
    G.frame_pending = 0;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double dt = (double)(now.QuadPart - G.last.QuadPart) / G.qpf.QuadPart; G.last = now;
    G.t += fmin(dt, 0.1) * G.speed;
    G.tick++; tick_leds();
    if (G.net.s == INVALID_SOCKET && !G.connecting && GetTickCount() - G.last_try >= 3000) {
      G.connecting = 1; G.full = 1;
      HANDLE th = CreateThread(NULL, 0, net_thread, hwnd, 0, NULL);
      if (th) CloseHandle(th); else G.connecting = 0;
    }
    if (G.dirty && GetTickCount() - G.dirty_at > 800) save_cfg();
    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {   // hidden in the tray: keep the LEDs running, skip repaints
      if (G.full) InvalidateRect(hwnd, NULL, FALSE);
      else if (G.effect || G.rainbow || G.tick % 16 == 0) { RECT r = G.canvas; InflateRect(&r, 1, 1); InvalidateRect(hwnd, &r, FALSE); }
    }
    return 0;
  }
  case WM_NET:
    G.connecting = 0; G.full = 1;
    if (lp) { Net *n = (Net *)lp; G.nctrl_seen = n->nctrl; adopt(n); G.last_send = 0; }
    else { G.last_try = GetTickCount(); launch_openrgb(); }
    return 0;
  case WM_LBUTTONDOWN: {
    int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp), h = hit(x, y);
    SetFocus(hwnd);
    if (h >= 100 && h < 100 + NFX) { G.effect = h - 100; mark_dirty(); }
    else if (h == 200 || h == 201 || h == 203) { G.slider = h; SetCapture(hwnd); set_slider(h, x); }
    else if (h == 300 || h == 301) pick_color(h == 300 ? &G.c1 : &G.c2);
    else if (h == 302) { G.rainbow = !G.rainbow; mark_dirty(); }
    else if (h == 400) transform(&G.net.items[G.sel], 1, 1);
    else if (h == 403) { G.net.items[G.sel].hidden ^= 1; mark_dirty(); }
    else if (h == 500) {   // resize: remember where in the handle it was grabbed so the corner doesn't jump
      Item *it = &G.net.items[G.sel]; float ppu = rw(G.canvas) / CW, w, hh; isize(it, &w, &hh);
      G.drag = 2; SetCapture(hwnd);
      G.dox = (x - G.canvas.left) / ppu - (it->x + w); G.doy = (y - G.canvas.top) / ppu - (it->y + hh);
    }
    else if (h == 401 || h == 402) resize_zone(&G.net.items[G.sel], (h == 401 ? -1 : 1) * (wp & MK_SHIFT ? 10 : 1));
    else if (h >= 2000) {
      Item *it = &G.net.items[h - 2000]; float ppu = rw(G.canvas) / CW;
      G.sel = h - 2000; G.drag = 1; SetCapture(hwnd);
      G.dox = (x - G.canvas.left) / ppu - it->x; G.doy = (y - G.canvas.top) / ppu - it->y;
    } else if (h >= 1000) G.sel = h - 1000;
    else if (h == 1) G.sel = -1;
    redraw(); return 0;
  }
  case WM_MOUSEMOVE: {
    int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
    if (!G.tracking) { TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, hwnd, 0}; TrackMouseEvent(&t); G.tracking = 1; }
    if (G.slider) { set_slider(G.slider, x); redraw(); }
    else if (G.drag == 2 && G.sel >= 0) {   // corner drag sets the box size; X and Y scale independently
      Item *it = &G.net.items[G.sel]; float ppu = rw(G.canvas) / CW;
      float w = clampf((x - G.canvas.left) / ppu - G.dox - it->x, 1, CW - it->x), h = clampf((y - G.canvas.top) / ppu - G.doy - it->y, 1, CH - it->y);
      int odd = it->rot & 1;   // on a quarter turn the box's width spans the grid's rows
      float a = clampf(w / (odd ? it->gh : it->gw), 0.2f, 60.f), b = clampf(h / (odd ? it->gw : it->gh), 0.2f, 60.f);
      if (odd) { it->sy = a; it->sx = b; } else { it->sx = a; it->sy = b; }
      clamp_item(it); mark_dirty(); tick_leds(); redraw();
    } else if (G.drag && G.sel >= 0) {
      Item *it = &G.net.items[G.sel]; float ppu = rw(G.canvas) / CW;
      it->x = roundf((x - G.canvas.left) / ppu - G.dox);   // snap to whole canvas units
      it->y = roundf((y - G.canvas.top) / ppu - G.doy);
      clamp_item(it); mark_dirty(); tick_leds(); redraw();
    } else { int h = hit(x, y); if (h != G.hover) { G.hover = h; redraw(); } }
    return 0;
  }
  case WM_SETCURSOR:
    if (LOWORD(lp) == HTCLIENT) {
      POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
      if (G.drag == 2 || (!G.drag && hit(p.x, p.y) == 500)) { SetCursor(LoadCursor(NULL, IDC_SIZENWSE)); return TRUE; }
    }
    break;
  case WM_MOUSELEAVE: G.tracking = 0; if (G.hover) { G.hover = 0; redraw(); } return 0;
  case WM_LBUTTONUP: if (G.drag || G.slider) { G.drag = G.slider = 0; ReleaseCapture(); redraw(); } return 0;
  case WM_MOUSEWHEEL: {
    POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; ScreenToClient(hwnd, &p);
    int d = GET_WHEEL_DELTA_WPARAM(wp), h = hit(p.x, p.y);
    if (h >= 2000 || h == 500) { if (h != 500) G.sel = h - 2000; transform(&G.net.items[G.sel], 0, powf(1.1f, d / 120.f)); }
    else if (PtInRect(&G.list, p)) G.list_first = maxi(0, mini(G.list_first - d / 120, G.net.nitems - list_rows()));
    redraw(); return 0;
  }
  case WM_KEYDOWN:
    if (G.sel < 0) return 0;
    {
      Item *it = &G.net.items[G.sel]; int big = GetKeyState(VK_SHIFT) < 0; float st = big ? 10.f : 1.f;
      switch (wp) {
      case 'R': transform(it, 1, 1); break;
      case 'H': it->hidden ^= 1; break;
      case VK_ESCAPE: G.sel = -1; break;
      case VK_LEFT: it->x -= st; break;
      case VK_RIGHT: it->x += st; break;
      case VK_UP: it->y -= st; break;
      case VK_DOWN: it->y += st; break;
      case VK_OEM_PLUS: case VK_ADD: resize_zone(it, big ? 10 : 1); break;
      case VK_OEM_MINUS: case VK_SUBTRACT: resize_zone(it, big ? -10 : -1); break;
      default: return 0;
      }
      if (G.sel >= 0) { clamp_item(&G.net.items[G.sel]); mark_dirty(); }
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
      AppendMenuW(m, MF_STRING, IDM_SHOW, L"Show"); AppendMenuW(m, MF_SEPARATOR, 0, NULL); AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
      SetForegroundWindow(hwnd);   // required, or the menu does not dismiss on outside click
      TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, NULL); DestroyMenu(m);
    }
    return 0;
  case WM_COMMAND:
    if (LOWORD(wp) == IDM_SHOW) { ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }
    else if (LOWORD(wp) == IDM_EXIT) { quitting = 1; DestroyWindow(hwnd); }
    return 0;
  case WM_DESTROY: {
    NOTIFYICONDATAW nid = {sizeof nid, hwnd, 1}; Shell_NotifyIconW(NIM_DELETE, &nid);
    save_cfg(); PostQuitMessage(0); return 0;
  }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
  (void)hp; (void)cmd;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
  G.speed = 1; G.bright = 1; G.fps = 60; G.effect = 2; G.c1 = 0x00e5ff; G.c2 = 0xff2d95;
  G.sel = -1; G.net.s = INVALID_SOCKET; G.last_try = GetTickCount() - 3000;
  QueryPerformanceFrequency(&G.qpf); QueryPerformanceCounter(&G.last);
  load_cfg();
  WNDCLASSW wc = {0};
  wc.lpfnWndProc = wndproc; wc.hInstance = hi; wc.lpszClassName = L"CanvasLED";
  wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
  RegisterClassW(&wc);
  UINT dpi = GetDpiForSystem();
  HWND hwnd = CreateWindowExW(0, L"CanvasLED", L"Canvas LED", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                              MulDiv(1280, dpi, 96), MulDiv(800, dpi, 96), NULL, NULL, hi, NULL);
  if (!hwnd) return 1;
  ShowWindow(hwnd, show);
  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
  if (G.net.s != INVALID_SOCKET) closesocket(G.net.s);
  WSACleanup();
  return 0;
}
