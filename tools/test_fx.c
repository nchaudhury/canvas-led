// Checks the effects and their settings against the app's own source, with no window or hardware:
//   zig cc -target x86_64-windows-gnu tools/test_fx.c -o test_fx.exe -luser32 -lgdi32 -lws2_32 -lcomdlg32 -ladvapi32 -lshell32
#define BUNDLE OpenRGB-1.1   // the standalone exe's half too; nothing here runs the install
#include "../src/main.c"
#undef NDEBUG
#include <assert.h>

static float light(uint32_t c) { return (c >> 16 & 255) + (c >> 8 & 255) + (c & 255); }
static int far_apart(uint32_t a, uint32_t b) { int d = 0; for (int k = 0; k < 24; k += 8) d = maxi(d, abs((int)(a >> k & 255) - (int)(b >> k & 255))); return d; }
// the color at fraction a of the way across the canvas in the effect's own direction
static uint32_t at(int e, float a, float t) {
  float r = look(e)->ang * 0.0174533f, c = cosf(r), s = sinf(r), l = (a - 0.5f) * (fabsf(c) * CW + fabsf(s) * CH);
  return fx(e, 0.5f + l * c / CW, 0.5f - l * s / CH, t);
}

#ifdef OWN_CRT   // build.ps1 -Test: linked against src/crt.c like the app. This is what only the tests need on top of it.
int printf(const char *f, ...) { va_list a; va_start(a, f); int r = __stdio_common_vfprintf(0, stdout, f, NULL, a); va_end(a); return r; }
int sprintf(char *b, const char *f, ...) { va_list a; va_start(a, f); int r = __stdio_common_vsprintf(0, b, (size_t)-1, f, NULL, a); va_end(a); return r; }
void _assert(const char *what, const char *file, unsigned line) { printf("%s:%u: failed: %s\n", file, line, what); fflush(NULL); ExitProcess(3); }
void __main(void) {}   // where the static runtime would run constructors
int main(void);
void test_start(void) { int r = main(); fflush(NULL); ExitProcess(r); }
#endif
static DWORD WINAPI deep(LPVOID p) { volatile char b[300000]; b[(size_t)p] = 42; return b[(size_t)p]; }   // far below what Windows has committed of the stack

static int click_at(int x, int y) { return hit(x, y); }   // main has a variable of that name

// Runs one frame at this time on the app's clock and reads what it sent at the other end, up to a marker sent after it.
// Bit k of the result: controller k got a packet, and its color is in col[k].
static int frame_at(SOCKET c, double ms, uint32_t col[2]) {
  G.last.QuadPart = (LONGLONG)(ms * 1000); tick_leds(); assert(send_pkt(G.net.s, 9, 0, NULL, 0));
  for (int got = 0;;) {
    uint32_t h[4], ds; uint8_t b[10]; assert(recv_all(c, h, 16) && !memcmp(h, "ORGB", 4));
    if (h[1] == 9) return got;
    assert(h[1] < 2 && !(got >> h[1] & 1) && h[2] == 1050 && h[3] == 10 && recv_all(c, b, 10)); memcpy(&ds, b, 4);
    assert(ds == 10 && b[4] == 1 && !b[5] && !b[9]);
    col[h[1]] = RGB3(b[6], b[7], b[8]); got |= 1 << h[1];
  }
}

// What the server sends on its own: bytes into the app's socket (a header, then n bytes of body), and how many wait there once they have arrived.
static void srv_send(SOCKET c, const char *magic, uint32_t id, uint32_t size, int hdr, int body) {
  uint8_t b[700] = {0}; uint32_t h[3] = {0, id, size}; memcpy(b, magic, 4); memcpy(b + 4, h, 12); assert(hdr <= 16 && body <= 600 && (hdr == 16 || !body));
  assert(send(c, (char *)b, hdr + body, 0) == hdr + body);
}
static u_long waiting(u_long want) { u_long a = 0; for (int i = 0; i < 400 && (ioctlsocket(G.net.s, FIONREAD, &a), a < want); i++) Sleep(5); return a; }
static void relink(SOCKET ls, struct sockaddr_in *sa, SOCKET *c) {   // a fresh connection, as net_thread leaves it after a reconnect
  DWORD to = 5000; closesocket(*c); assert(G.net.s == INVALID_SOCKET); G.net.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); G.net.skip = 0;
  assert(!connect(G.net.s, (struct sockaddr *)sa, sizeof *sa)); *c = accept(ls, NULL, NULL); assert(*c != INVALID_SOCKET); setsockopt(*c, SOL_SOCKET, SO_RCVTIMEO, (char *)&to, 4);
}

int main(void) {
  fx_defaults(); EVERY_LOOK(l->c1 = 0xffffff; l->c2 = 0)
  // the defaults look like version 0.4: Sweep goes left-right and back, Wave runs right on its old slant
  for (float t = 0; t < 10; t += 0.07f) for (float u = 0; u <= 1; u += 0.1f) {
    float p = fabsf(fr(t * 0.2f) * 2.f - 1.f) * 1.1f - 0.05f, shift = 0.5f;
    assert(far_apart(fx(SWEEP, u, 0.3f, t), mix(0xffffff, 0, clampf((p - u) / 0.04f + 0.5f, 0, 1))) <= 3);
    assert(far_apart(fx(WAVE, u, 0.3f, t), hue(u * 0.85f + 0.3f * 0.15f - t * 0.25f - shift)) <= 12);
  }
  for (int g = 0; g <= 360; g += 15) {   // every angle: things move from 0 to 1 along it
    look(COMET)->ang = look(SWEEP)->ang = look(FIRE)->ang = look(WAVE)->ang = g; look(SWEEP)->flip = 1;
    assert(light(at(COMET, 0.49f, 0.5f / 0.35f)) > 600 && at(COMET, 0.6f, 0.5f / 0.35f) == 0);   // head at the middle, dark ahead of it
    assert(light(at(COMET, 0.69f, 0.7f / 0.35f)) > 600);                                          // later, further along
    assert(at(SWEEP, 0.2f, 1.25f) == 0xffffff && at(SWEEP, 0.8f, 1.25f) == 0);                    // one way: color 1 moves in from the start
    assert(at(SWEEP, 0.2f, 3.75f) == 0 && at(SWEEP, 0.8f, 3.75f) == 0xffffff);                    // then color 2 does
    look(OCEAN)->ang = g; look(OCEAN)->size = 0; int hit = 0;                                      // Ocean Wave moves along it too: its head reaches the middle, dark ahead of it
    for (float t = 0; t < 20; t += 0.02f) hit += light(at(OCEAN, 0.49f, t)) > 700 && at(OCEAN, 0.55f, t) == 0;
    assert(hit);
    float base = 0, tip = 0; for (float t = 0; t < 20; t += 0.1f) { base += light(at(FIRE, 0.1f, t)); tip += light(at(FIRE, 0.9f, t)); }
    assert(base > 2 * tip);
    float l = fabsf(cosf(g * 0.0174533f)) * CW + fabsf(sinf(g * 0.0174533f)) * CH;
    assert(far_apart(at(WAVE, 0.4f, 1), at(WAVE, 0.4f + 0.1f * 362 / l, 1.4f)) < 6);              // the same color, further along
  }
  for (int e = 0; e < NFX; e++) if (FX_FLIP[e]) {   // the switch does something
    int d = 0; for (float u = 0.05f; u < 1; u += 0.1f) { look(e)->flip = 0; uint32_t c = fx(e, u, 0.3f, 2.1f); look(e)->flip = 1; d = maxi(d, far_apart(c, fx(e, u, 0.3f, 2.1f))); }
    assert(d > 60);
  }
  fx_defaults(); look(OCEAN)->size = 0;   // Ocean Wave: never runs backwards (a point only jumps up, as the head arrives, or fades), and the waves come unevenly
  float was = 999, hit = 0, lo = 99, hi = 0; int waves = 0;
  for (float t = 0; t < 300; t += 0.02f) {
    float k = light(fx(OCEAN, 0.5f, 0.5f, t)); assert(k <= was || k > 400);
    if (k > was) { if (waves++) { lo = fminf(lo, t - hit); hi = fmaxf(hi, t - hit); } hit = t; }
    was = k;
  }
  printf("Ocean Wave: %d waves, %.1f to %.1f s apart\n", waves, lo, hi); assert(waves > 40 && hi > 2 * lo);
  fx_defaults(); EVERY_LOOK(l->c1 = 0xffffff; l->c2 = 0)
  look(COMET)->size = 30; look(COMET)->fade = 10;   // a thick head and a short tail
  assert(at(COMET, 0.25f, 0.5f / 0.35f) == 0xffffff && light(at(COMET, 0.15f, 0.5f / 0.35f)) < 400 && at(COMET, 0.05f, 0.5f / 0.35f) == 0);
  look(SWEEP)->flip = 1;   // however soft the edge, each pass ends on a single color
  for (float b = 1; b <= 100; b += 9) { look(SWEEP)->fade = b; assert(light(at(SWEEP, 1, 2.499f)) > 750 && light(at(SWEEP, 0, 2.501f)) > 750); }
  look(TWINKLE)->c2 = 0x0000ff; look(TWINKLE)->fade = 5; int back = 0;
  for (float u = 0; u < 1; u += 0.02f) back += fx(TWINKLE, u, 0.5f, 3) == 0x0000ff;
  assert(back > 40);   // mostly background
  look(RIPPLE)->fade = 10; int dark = 0; for (float u = 0; u < 1; u += 0.01f) dark += fx(RIPPLE, u, 0.5f, 3) == 0;
  assert(dark > 80);   // thin rings
  look(CYCLE)->fade = 0; assert(fx(CYCLE, 0, 0, 3) == 0xffffff);
  look(BREATHE)->fade = 50; for (float t = 0; t < 5; t += 0.1f) assert(light(fx(BREATHE, 0, 0, t)) > 370);
  fx_defaults(); EVERY_LOOK(l->px = 0.25f; l->py = 0.75f)   // a moved center: rings are even around it, and Spin's opposite sides are half the spectrum apart
  for (float t = 0; t < 5; t += 0.3f) for (float o = 0.02f; o < 0.25f; o += 0.05f) {
    assert(far_apart(fx(RIPPLE, 0.25f - o, 0.75f, t), fx(RIPPLE, 0.25f + o, 0.75f, t)) < 4);
    assert(far_apart(fx(SPIN, 0.25f - o, 0.75f, t), fx(SPIN, 0.25f + o, 0.75f, t) ^ 0xffffff) < 4);
  }
  // layout files: settings come back, bad values are clamped, a file without them resets to the defaults
  wchar_t f[MAX_PATH + 32]; cfg_path(f, L"test_fx.cfg");
  fx_defaults(); G.effect = FIRE; G.slot[WAVE] = 2; G.slot[FIRE] = 3; G.fps = 60; *look(WAVE) = (Look){0, 0.5f, 0x123456, 0xabcdef, 1, 37, 1, 0.25f, 1, 500, 40}; G.t[WAVE][2] = 12.345; G.t[FIRE][3] = 7;
  Snap a, b; snap_take(&a);
  assert(save_cfg_to(f, 0)); fx_defaults(); G.effect = 0; load_cfg(f, 0); snap_take(&b);
  assert(snap_eq(&a, &b) && look(WAVE)->ang == 37 && G.look[WAVE][0].ang == 344);          // each effect returns to its last used preset
  assert(fabs(G.t[WAVE][2] - 12.345) < 1e-5 && G.t[FIRE][3] == 0);                         // speed 0 comes back at the moment it stopped
  FILE *o = _wfopen(f, L"w");   // version 0.4: one set of settings, which every preset starts from
  fputs("effect\t1\nspeed\t2\nbright\t0.5\nc1\tff8800\nc2\t00ff00\nrainbow\t1\nfps\t30\n", o); fclose(o); load_cfg(f, 0);
  EVERY_LOOK(assert(l->speed == 2 && l->bright == 0.5f && l->c1 == 0xff8800 && l->c2 == (FX_BACK[e] ? 0 : 0x00ff00) && l->size == FX_SIZE[e].def && l->fade == FX_FADE[e].def && l->rainbow && l->ang == (e == WAVE ? 344 : e == FIRE ? 90 : 0) && !l->flip && l->px == 0.5f && !G.slot[e]))
  o = _wfopen(f, L"w");   // a file from before Ocean Wave: the effect starts in its own color, not in those of the effect that was on
  fputs("effect\t5\nspeed\t2\nc1\tffffff\nrainbow\t1\npreset\t5\t0\t1\t2 1 ffffff 0 1 0 0 0.5 0.5 0 15 90\n", o); fclose(o); load_cfg(f, 0);
  assert(look(COMET)->rainbow && look(COMET)->speed == 2 && !look(OCEAN)->rainbow && look(OCEAN)->c1 == 0x38b6ff && look(OCEAN)->speed == 1);
  o = _wfopen(f, L"w");
  fputs("effect\t1\npreset\t1\t3\t1\t-1 nan 1ffffff 0 9 999 9 nan 7 nan 0 -3\npreset\t99\t0\t1\t1 1 0 0 0 0 0 0 0 0 9 9\npreset\t-1\t0\t1\t1 1 0 0 0 0 0 0 0 0 9 9\npreset\t1\t4\t1\t1 1 0 0 0 0 0 0 0 0 9 9\npreset\t2\t1\t1\t1 1\n", o); fclose(o); load_cfg(f, 0);
  Look want = {0, 0, 0xffffff, 0, 1, 360, 1, 0, 1, 60, 0};
  assert(G.slot[WAVE] == 3 && !memcmp(look(WAVE), &want, sizeof want) && G.t[WAVE][3] == 0 && G.slot[SWEEP] == 0);   // clamped, and lines that make no sense are skipped
  // a device's own color: survives a layout file, replaces the effect on its LEDs, and can be undone
  G.net.s = INVALID_SOCKET; fx_defaults(); G.effect = SOLID; G.nsaved = 0;
  for (int k = 0; k < 2; k++) { Item *it = push_item(&G.net.items, &G.net.nitems); sprintf(it->key, "dev|loc|%d", k); it->n = it->gw = it->gh = 1; it->gx = calloc(1, 2); it->gy = calloc(1, 2); it->col = calloc(1, 4); default_scale(it); }
  tick_leds(); assert(G.net.items[0].col[0] == 0x00e5ff && G.net.items[1].col[0] == 0x00e5ff);
  checkpoint(0); G.net.items[1].own = OWN | 0x102030; look(SOLID)->bright = 0;
  tick_leds(); assert(G.net.items[0].col[0] == 0 && G.net.items[1].col[0] == 0x102030);      // also when the effect is dark
  assert(save_cfg_to(f, 0)); G.nsaved = 0; load_cfg(f, 0);
  assert(G.nsaved == 2 && G.saved[find_saved("dev|loc|0")].own == 0xffffff && G.saved[find_saved("dev|loc|1")].own == (OWN | 0x102030));
  assert(undo_step() && G.net.items[1].own == 0xffffff);
  // redo: brings back what undo took, in order, until something else changes; a save or a click that changed nothing does not end it
  { Item *it = &G.net.items[1]; assert(redo_step() && it->own == (OWN | 0x102030) && !redo_step() && undo_step() && it->own == 0xffffff && !undo_step());
    for (int k = 1; k < 4; k++) { checkpoint(0); it->x = 10.f * k; mark_dirty(); }
    assert(!G.nredo && undo_step() && undo_step() && it->x == 10); checkpoint(0); opened(L"x.cfg"); G.file[0] = 0;
    assert(redo_step() && it->x == 20 && redo_step() && it->x == 30 && !redo_step() && undo_step() && it->x == 20);
    BYTE ks[256] = {[VK_CONTROL] = 0x80}, up[256] = {0}; SetKeyboardState(ks); wndproc(NULL, WM_KEYDOWN, 'Y', 0); assert(it->x == 30);
    wndproc(NULL, WM_KEYDOWN, 'Z', 0); assert(it->x == 20); SetKeyboardState(up);
    checkpoint(2); it->x = 21; mark_dirty(); assert(undo_step() && it->x == 20); checkpoint(2); it->x = 22; mark_dirty();   // a nudge right after an undo is a step of its own
    assert(!redo_step() && undo_step() && it->x == 20);
    for (int k = 0; k < 2 * NUNDO; k++) { checkpoint(0); it->x = 100.f + k; mark_dirty(); }
    int n = 0; while (undo_step()) n++; assert(n == NUNDO); while (redo_step()) n--; assert(!n && it->x == 99.f + 2 * NUNDO); while (undo_step()) {} mark_dirty(); it->x = 0; }
  // a shape with a name that is not ASCII and a place with decimals survive a layout file
  uint16_t xy[] = {0, 0, 2, 1}; G.net.items[0].x = 12.34f; G.shapes = calloc(1, sizeof(Shape)); G.nshapes = 1;
  *G.shapes = (Shape){.key = "dev|loc|0", .name = L"L\xfc" L"fter 1", .w = 3, .h = 2, .n = 2, .xy = xy};
  assert(save_cfg_to(f, 0)); G.nsaved = G.nshapes = 0; load_cfg(f, 0);
  assert(G.saved[find_saved("dev|loc|0")].x == 12.34f && G.nshapes == 1 && !wcscmp(G.shapes[0].name, L"L\xfc" L"fter 1") && !strcmp(G.shapes[0].key, "dev|loc|0"));
  assert(G.shapes[0].w == 3 && G.shapes[0].h == 2 && G.shapes[0].n == 2 && !memcmp(G.shapes[0].xy, xy, sizeof xy)); G.nshapes = 0;
  // the C runtime functions src/crt.c stands in for: text that does not fit is cut off and ended
  wchar_t w[32]; char nc[4]; assert(swprintf(w, 32, L"%.*ls %g %g", 3, L"Device", 12.5, 7.0) == 10 && !wcscmp(w, L"Dev 12.5 7"));
  assert(swprintf(w, 4, L"%ls", L"Device") < 0 && !wcscmp(w, L"Dev") && snprintf(nc, 4, "%s", G.saved[0].key) == 9 && !strcmp(nc, "dev") && hypotf(3, 4) == 5);
  DWORD code = 0; HANDLE th = CreateThread(NULL, 0, deep, NULL, 0, NULL); assert(th && !WaitForSingleObject(th, 5000) && GetExitCodeThread(th, &code) && code == 42);
  // several selected devices: they move, scale and hide as one and keep their arrangement; the others stay put
  push_item(&G.net.items, &G.net.nitems); Item *i0 = &G.net.items[0], *i1 = i0 + 1, *i2 = i0 + 2;
  for (int k = 0; k < 3; k++) { i0[k].gw = k == 1 ? 4 : 2; i0[k].gh = 1; i0[k].sx = i0[k].sy = 5; i0[k].x = 100 + 40 * k; i0[k].y = 50; }
  i1->rot = 1; select_only(0); select_toggle(1); assert(nsel() == 2 && G.sel == 1);
  move_sel(-500, 10); assert(i0->x == 0 && i1->x == 40 && i0->y == 60 && i1->y == 60 && i2->x == 180);   // stops as one at the edge
  scale_sel(0, 60, 2, 3, 0); assert(i0->sx == 10 && i0->sy == 15 && i1->sx == 15 && i1->sy == 10 && i1->x == 80 && i1->y == 60 && i2->sx == 5);   // turned: its width is sy
  scale_sel(0, 60, 1000, 1000, 1); float bx, by, bw, bh;
  assert(sel_box(&bx, &by, &bw, &bh) == 2 && bx > -0.01f && by > -0.01f && bx + bw < CW + 0.01f && by + bh < CH + 0.01f && fabsf(i0->sy / i0->sx - 1.5f) < 0.001f);   // fits, same shape
  scale_sel(bx, by, 0, 0, 0); assert(i0->sx > 0.199f && i1->sx > 0.199f && i0->sx < 0.5f);
  i0->hidden = 1; float hx = i0->x; hide_sel(); assert(i0->hidden && i1->hidden && !i2->hidden);      // some hidden: hide the rest
  move_sel(5, 5); assert(i0->x == hx); hide_sel(); assert(!i0->hidden && !i1->hidden);                 // then show them all
  select_toggle(1); assert(nsel() == 1 && G.sel == 0); select_toggle(0); assert(!nsel() && G.sel == -1);
  // properties: X, Y, W, H set the box around the selection, inside the canvas, and leave the other devices alone
  i0->rot = i1->rot = 0; i0->sx = i0->sy = i1->sx = i1->sy = 5; i0->x = i0->y = 10; i1->x = 30; i1->y = 10; select_only(0);
  set_field(0, 50); set_field(1, 999); set_field(2, 20); set_field(3, 0);
  assert(i0->x == 50 && i0->y == CH - 5 && fabsf(i0->sx - 10) < 0.001f && i0->sy > 0.199f && i1->x == 30 && i1->sx == 5);
  // the panel: properties exist only with a selection, a folded card takes no clicks, and scrolling stops at the end
  G.s = 1; G.W = 1264; G.H = 681; G.scroll = 99999; G.closed = 0; layout();
  assert(G.scroll == G.total - rh(G.view) && G.scroll > 0 && G.dock.top == G.panel.bottom - rh(G.dock) && rh(G.dock) > 0);
  select_only(-1); G.scroll = 0; layout(); assert(!rh(G.dock) && click_at(G.fxr[0].left + 5, G.fxr[0].top + 5) == 100 && click_at(G.sec[0].left + 20, G.sec[0].top + 10) == 800);
  int tx = G.fxr[0].left + 5, ty = G.fxr[0].top + 5; G.closed = 1; layout(); assert(click_at(tx, ty) != 100 && G.sec[1].top < ty + 44);
  G.net.items[2].hidden = 1; select_only(2); set_field(0, 5); layout(); assert(click_at(G.fld[0].left + 5, G.fld[0].top + 5) == 0 && click_at(G.visr.left + 5, G.visr.top + 5) == 403);   // hidden: no place to edit, but it can be shown again
  // renaming: click the name (or F2) and type; saved with the layout, undone like any change, and never mistaken for shortcuts
  #define KEY(c) wndproc(NULL, WM_CHAR, c, 0)
  #define TYPE(s) for (const wchar_t *q = s; *q; q++) KEY(*q)
  Item *nm = &G.net.items[1]; wcscpy(nm->name, L"Board: Header"); nm->lab = 7; nm->hidden = 0; select_only(1); layout();
  assert(!wcscmp(item_name(nm), L"Header") && click_at(G.namer.left + 5, G.namer.top + 5) == 424);
  wndproc(NULL, WM_LBUTTONDOWN, 0, MAKELPARAM(G.namer.left + 5, G.namer.top + 5)); assert(G.edit == 424);
  int rot = nm->rot; wndproc(NULL, WM_KEYDOWN, 'R', 0); TYPE(L"  F\xfc" L"r | R#1\t"); assert(!G.edit && nm->rot == rot && !nm->hidden && !wcscmp(item_name(nm), L"F\xfc" L"r | R#1"));   // Tab ends it; no spaces around it
  assert(save_cfg_to(f, 0)); G.nsaved = 0; load_cfg(f, 0); assert(!wcscmp(G.saved[find_saved(nm->key)].alias, L"F\xfc" L"r | R#1") && !G.saved[find_saved(G.net.items[0].key)].alias[0]);
  wndproc(NULL, WM_KEYDOWN, VK_F2, 0); TYPE(L"no\x1b"); assert(!G.edit && !wcscmp(item_name(nm), L"F\xfc" L"r | R#1"));      // Esc keeps the old name
  wndproc(NULL, WM_KEYDOWN, VK_F2, 0); KEY('\r'); assert(!wcscmp(item_name(nm), L"F\xfc" L"r | R#1"));                       // so does Enter with nothing typed
  wndproc(NULL, WM_KEYDOWN, VK_F2, 0); KEY(VK_BACK); wndproc(NULL, WM_KILLFOCUS, 0, 0); assert(!G.edit && !wcscmp(item_name(nm), L"Header"));   // erased: its own name again
  assert(undo_step() && !wcscmp(item_name(nm), L"F\xfc" L"r | R#1") && undo_step() && !wcscmp(item_name(nm), L"Header"));
  wndproc(NULL, WM_KEYDOWN, VK_F2, 0); for (int k = 0; k < 62; k++) KEY('x');
  TYPE(L"\xd83d\xde00"); assert(wcslen(G.ebuf) == 62); KEY(VK_BACK); TYPE(L"\xd83d\xde00"); assert(wcslen(G.ebuf) == 63); KEY('x'); assert(wcslen(G.ebuf) == 63);   // full, and an emoji is never cut in half
  KEY(VK_BACK); assert(wcslen(G.ebuf) == 61); TYPE(L"\xd83d\xde00\r"); assert(save_cfg_to(f, 0)); G.nsaved = 0; load_cfg(f, 0); assert(wcslen(nm->alias) == 63 && !wcscmp(G.saved[find_saved(nm->key)].alias, nm->alias));
  assert(undo_step()); select_toggle(0); layout(); assert(click_at(G.dock.left + 20, G.dock.top + 20) != 424); wndproc(NULL, WM_KEYDOWN, VK_F2, 0); assert(!G.edit);   // one device at a time
  // folded cards are remembered, but not by layout files
  G.closed = 5; assert(save_cfg_to(f, 1)); G.closed = 0; load_cfg(f, 0); assert(!G.closed); load_cfg(f, 1); assert(G.closed == 5);
  // snap to grid: dragging puts the selection's corner on the grid and keeps its arrangement, resizing puts the opposite corner there; off, it follows the mouse
  G.closed = 0; G.fps = 60; i0 = &G.net.items[0]; i1 = i0 + 1; i0->rot = i1->rot = i0->hidden = i1->hidden = 0; i0->gw = i1->gw = 2; i0->gh = i1->gh = 1;
  #define AT(u, v) MAKELPARAM(G.canvas.left + lroundf((u) * ppu), G.canvas.top + lroundf((v) * ppu))
  for (int on = 0; on < 2; on++) {
    i0->sx = i0->sy = i1->sx = i1->sy = 5; i0->x = 13; i0->y = 10; i1->x = 40; i1->y = 17; select_only(0); select_toggle(1); layout();
    float ppu = rw(G.canvas) / CW; assert(click_at(G.snapr.left + 5, G.snapr.top + 5) == 703);
    if (on) wndproc(NULL, WM_LBUTTONDOWN, 0, MAKELPARAM(G.snapr.left + 5, G.snapr.top + 5));
    assert(G.snap == on && nsel() == 2);
    G.drag = 1; G.sel = 1; G.moved = 0; G.dox = G.doy = 0; wndproc(NULL, WM_MOUSEMOVE, 0, AT(74, 52));   // i1 to 74, 52: the box to 47, 45
    assert(i0->x == (on ? 48 : 47) && i0->y == (on ? 46 : 45) && i1->x - i0->x == 27 && i1->y - i0->y == 7);
    select_only(0); G.drag = 2; wndproc(NULL, WM_MOUSEMOVE, 0, AT(i0->x + 28.7f, i0->y + 0.5f));
    assert(fabsf(2 * i0->sx - (on ? 28 : 28.7f)) < 0.3f && fabsf(i0->sy - (on ? 2 : 1)) < 0.3f);   // not flattened to nothing
    G.drag = 0;
  }
  assert(save_cfg_to(f, 1)); G.snap = 0; load_cfg(f, 0); assert(!G.snap); load_cfg(f, 1); assert(G.snap);   // remembered, but not by layout files
  // the panel's edge: dragging it widens the panel and shrinks the canvas, within limits that follow the window; a click alone changes nothing
  layout(); int pl = G.panel.left, cw = rw(G.canvas), gx = pl - 6, gy = G.H / 2; assert(rw(G.panel) == 312 && click_at(gx, gy) == 704);
  #define DRAG_TO(x) (wndproc(NULL, WM_LBUTTONDOWN, 0, MAKELPARAM(gx, gy)), wndproc(NULL, WM_MOUSEMOVE, 0, MAKELPARAM(x, gy)), wndproc(NULL, WM_LBUTTONUP, 0, MAKELPARAM(x, gy)), layout())
  DRAG_TO(gx); assert(G.panel.left == pl);
  DRAG_TO(gx - 200); assert(G.panel.left == pl - 200 && rw(G.canvas) < cw && G.canvas.right < G.grip.left && !G.drag);
  G.W = 846; layout(); assert(rw(G.panel) == 312); G.W = 1264; layout(); assert(rw(G.panel) == 512);   // a small window only borrows the space
  assert(save_cfg_to(f, 1)); G.side = 0; load_cfg(f, 0); assert(!G.side); load_cfg(f, 1); assert(G.side == 512);
  gx = G.panel.left - 6; DRAG_TO(0); assert(rw(G.panel) == 1264 - 548); gx = G.panel.left - 6; DRAG_TO(1263); assert(rw(G.panel) == 312);
  // the Razer ARGB controller, and only its control interface, is found from the location OpenRGB reports (rdstr turned each # into a space)
  char path[128];
  assert(razer_argb_path("HID: \\\\?\\HID VID_1532&PID_0F1F&MI_00 a&12345678&0&0000 {4d1e55b2}", path) && !strcmp(path, "\\\\?\\HID#VID_1532&PID_0F1F&MI_00#a&12345678&0&0000#{4d1e55b2}"));
  assert(razer_argb_path("HID: \\\\?\\hid vid_1532&pid_0f1f&mi_00 a {b}", path));
  assert(!razer_argb_path("HID: \\\\?\\HID VID_1532&PID_0F1F&MI_01 a {b}", path) && !razer_argb_path("HID: \\\\?\\HID VID_1532&PID_00B3&MI_00 a {b}", path));
  assert(!razer_argb_path("HID: mock/Razer", path) && !razer_argb_path("", path));
  assert(launch_how(0) == LAUNCH_EXE);                        // no service: zip install, or the bundle's first run
  assert(launch_how(SERVICE_STOPPED) == LAUNCH_SERVICE);
  assert(launch_how(SERVICE_START_PENDING) == LAUNCH_WAIT);   // still scanning devices
  assert(launch_how(SERVICE_RUNNING) == LAUNCH_WAIT);
  assert(launch_how(SERVICE_STOP_PENDING) == LAUNCH_WAIT);
  assert(launch_how((DWORD)-1) == LAUNCH_WAIT);               // could not ask: never guess
  // only a service that runs from our own folder may be repointed
  const wchar_t *ours = L"C:\\Program Files\\Canvas LED\\OpenRGB-1.1";
  assert(our_service(L"\"C:\\Program Files\\Canvas LED\\OpenRGB-1.1\\OpenRGB.exe\"", ours));
  assert(our_service(L"\"c:\\program files\\canvas led\\OpenRGB-1.0\\OpenRGB.exe\"", ours));   // an older bundle
  assert(our_service(L"C:\\Program Files\\Canvas LED\\OpenRGB-1.1\\OpenRGB.exe", ours));        // added by hand without quotes
  assert(!our_service(L"\"C:\\Program Files\\OpenRGB\\OpenRGB.exe\"", ours));                   // the MSI's
  assert(!our_service(L"\"C:\\Program Files\\Canvas LED 2\\OpenRGB.exe\"", ours) && !our_service(L"", ours));
  // RAM and GPU are slow
  assert(ctrl_slow(1, "") && ctrl_slow(2, "") && ctrl_slow(0, "I2C: bus 0, address 0x71") && !ctrl_slow(5, "HID: x"));
  static const int rates[] = {30, 50, 60, 97, 144};
  for (int k = 0; k < 10; k++) {   // the cap holds on average at any frame rate, with even frames and with ones up to 1 ms early or late
    Ctrl s = {.slow = 1}, q = {0}; int a = 0, b = 0, fps = rates[k / 2];
    for (int i = 0; i < fps * 10; i++) { double ms = 5000 + i * 1000.0 / fps + k % 2 * (rnd(i, 0) / 32768.0 - 1); a += ctrl_due(&s, ms); b += ctrl_due(&q, ms); }
    assert(abs(a - 300) <= 3 && b == fps * 10);
  }
  Ctrl late = {.slow = 1, .next = 100}; assert(ctrl_due(&late, 5000) && !ctrl_due(&late, 5017) && ctrl_due(&late, 5034));   // no burst after a pause
  // what a server receives from a fast controller (0) and a slow one (1) that show the same color
  WSADATA wsa; assert(!WSAStartup(MAKEWORD(2, 2), &wsa));
  struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; int sl = sizeof sa; DWORD to = 5000;
  SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); assert(!bind(ls, (struct sockaddr *)&sa, sl) && !listen(ls, 1) && !getsockname(ls, (struct sockaddr *)&sa, &sl));
  G.net = (Net){.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP), .nctrl = 2, .ctrls = calloc(2, sizeof(Ctrl)), .frame = calloc(52, 1), .prev = calloc(52, 1), .frame_len = 52};
  for (uint32_t k = 0; k < 2; k++) {
    Item *it = push_item(&G.net.items, &G.net.nitems); it->ctrl = k; it->n = it->gw = it->gh = 1; it->gx = calloc(1, 2); it->gy = calloc(1, 2); it->col = calloc(1, 4); default_scale(it);
    uint32_t h[5] = {0, k, 1050, 10, 10}; memcpy(h, "ORGB", 4); memcpy(G.net.frame + 26 * k, h, 20); G.net.frame[26 * k + 20] = 1;
    G.net.ctrls[k] = (Ctrl){.n = 1, .off = 26 * k, .slow = k};
  }
  assert(!connect(G.net.s, (struct sockaddr *)&sa, sl)); SOCKET c = accept(ls, NULL, NULL); assert(c != INVALID_SOCKET);
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (char *)&to, 4);
  fx_defaults(); G.effect = CYCLE; G.blink = NULL; G.qpf.QuadPart = 1000000; G.last_send = 0;
  double ms = 5000, step = 1000.0 / 60; uint32_t col[2]; int got = frame_at(c, ms, col), slow = 0, i = 0; assert(got == 3);
  for (; i < 600 || got != 1 || ms - G.last_send > 500; i++) {   // moving, until a frame that skipped the slow one, well before the next keepalive
    *clk() += 0.05; got = frame_at(c, ms += step, col); slow += got >> 1; assert(got & 1 && col[0] == G.net.items[0].col[0]);
  }
  assert(abs(slow - i / 2) <= i / 60 + 3 && col[1] != col[0]);
  double froze = ms; do got = frame_at(c, ms += step, col); while (!got);   // frozen: the slow one still gets the last color, by itself and soon
  assert(got == 2 && ms - froze <= 2 * 1000.0 / SLOW_FPS && col[1] == col[0] && col[0] == G.net.items[0].col[0]);
  double full = G.last_send; do got = frame_at(c, ms += step, col); while (!got);   // then nothing at all until the keepalive, which is for both
  assert(got == 3 && ms - full > 1000 && ms - full < 1001 + step);
  for (i = slow = 0; i < 300; i++) {   // the app at 30 fps, frames up to 1 ms early or late, keepalives in between: the slow one gets them all
    *clk() += 0.05; slow += frame_at(c, ms + (i + 1) * 1000.0 / 30 + rnd(i, 0) / 32768.0 - 1, col) >> 1;
  }
  ms += 10000; assert(slow >= 297);
  G.net.items[1].own = OWN | 0x102030; for (i = 0; i < 6; i++) frame_at(c, ms += step, col);
  for (i = slow = 0; i < 300; i++) {   // one moves, the other does not: that one gets the keepalive, on time, and nothing else
    full = G.last_send; *clk() += 0.05; got = frame_at(c, ms += step, col); slow += got >> 1; assert(got == (G.last_send != full ? 3 : 1) && ms - G.last_send < 1001);
  }
  assert(slow == 4 || slow == 5); assert(col[1] == 0x102030);
  // packets the server sends on its own: only id 100 (device list changed) reconnects; others are dropped, however their body arrives
  srv_send(c, "ORGB", 160, 600, 16, 100); assert(waiting(116) == 116);   // the header and a part of the body
  frame_at(c, ms += step, col); assert(G.net.s != INVALID_SOCKET && G.net.skip == 500 && !waiting(0));
  { char z[300] = {0}; assert(send(c, z, 300, 0) == 300); } assert(waiting(300) == 300);
  frame_at(c, ms += step, col); assert(G.net.s != INVALID_SOCKET && G.net.skip == 200 && !waiting(0));
  { char z[200] = {0}; assert(send(c, z, 200, 0) == 200); } srv_send(c, "ORGB", 161, 0, 16, 0); assert(waiting(216) == 216);   // the end of it, then a whole packet
  frame_at(c, ms += step, col); assert(G.net.s != INVALID_SOCKET && G.net.skip == 0 && !waiting(0));
  srv_send(c, "ORGB", 160, 8, 10, 0); assert(waiting(10) == 10);   // a header that is only partly there stays in the socket
  frame_at(c, ms += step, col); assert(G.net.s != INVALID_SOCKET && waiting(0) == 10);
  { uint8_t z[16]; uint32_t h[4] = {0, 0, 160, 8}; memcpy(z, h, 16); assert(send(c, (char *)z + 10, 6, 0) == 6); } assert(waiting(16) == 16);   // its rest
  frame_at(c, ms += step, col); assert(G.net.s != INVALID_SOCKET && G.net.skip == 8 && !waiting(0));
  { char z[8] = {0}; assert(send(c, z, 8, 0) == 8); } frame_at(c, ms += step, col); assert(G.net.skip == 0);
  { char z[300] = {0}; srv_send(c, "ORGB", 160, 300, 16, 0); assert(send(c, z, 300, 0) == 300); } srv_send(c, "ORGB", 100, 0, 16, 0); assert(waiting(332) == 332);   // two at once, id 100 second
  G.last.QuadPart += 1000; tick_leds(); assert(G.net.s == INVALID_SOCKET && GetTickCount() - G.last_try >= 3000);   // reconnects at once
  relink(ls, &sa, &c); srv_send(c, "ORGX", 160, 4, 16, 0); assert(waiting(16) == 16);   // a wrong magic closes it, to retry in 3 s
  G.last.QuadPart += 1000; tick_leds(); assert(G.net.s == INVALID_SOCKET && GetTickCount() - G.last_try < 1000);
  relink(ls, &sa, &c); srv_send(c, "ORGB", 160, (16u << 20) + 1, 16, 0); assert(waiting(16) == 16);   // so does a size over 16 MB
  G.last.QuadPart += 1000; tick_leds(); assert(G.net.s == INVALID_SOCKET);
  Net had = G.net; G.net = (Net){.s = INVALID_SOCKET};   // connected before OpenRGB found a device: the packet that reports one still reconnects
  relink(ls, &sa, &c); G.last.QuadPart += 1000; tick_leds(); assert(G.net.s != INVALID_SOCKET);
  srv_send(c, "ORGB", 100, 0, 16, 0); assert(waiting(16) == 16);
  G.last.QuadPart += 1000; tick_leds(); assert(G.net.s == INVALID_SOCKET && GetTickCount() - G.last_try >= 3000);
  G.net = had; relink(ls, &sa, &c);
  to = 50; setsockopt(G.net.s, SOL_SOCKET, SO_SNDTIMEO, (char *)&to, 4);   // a server that stops reading: the connection is closed, the app goes on
  for (i = 0; i < 1000000 && G.net.s != INVALID_SOCKET; i++) { G.last.QuadPart += 2000000; tick_leds(); }
  assert(G.net.s == INVALID_SOCKET);
  for (int told = 0; told < 2; told++) {   // a device found while the list is being read: the answer still arrives, and the list is read again right after
    relink(ls, &sa, &c); Net *n = calloc(1, sizeof *n); uint32_t len = 0; uint8_t *b; assert(n);
    srv_send(c, "ORGB", 160, 8, 16, 8); if (told) srv_send(c, "ORGB", 100, 0, 16, 0);
    srv_send(c, "ORGB", 40, 4, 16, 4); b = recv_pkt(G.net.s, 40, &len, &n->again); assert(b && len == 4 && n->again == told && !waiting(0)); free(b);
    n->s = G.net.s; wndproc(NULL, WM_NET, 0, (LPARAM)n); assert((G.net.s == INVALID_SOCKET) == told && (!told || GetTickCount() - G.last_try >= 3000)); net_close();
  }
  closesocket(c); closesocket(ls);
  {  // what a controller may claim: 3 zones of 30000 give no items (the result only), 1025 resizable empty zones give none, 2 zones of 30 are taken
    Net t = {0}; t.ctrls = calloc(2, sizeof(Ctrl)); assert(t.ctrls);
    uint32_t cnts[3][3] = {{30000, 30000, 30000}, {0}, {30, 30, 0}}; int nz[3] = {3, 1025, 2};
    for (int v = 0; v < 3; v++) {
      static uint8_t b[32768]; uint8_t *p = b; uint16_t u;
#define P16(x) (u = (uint16_t)(x), memcpy(p, &u, 2), p += 2)
#define P32(x) (memcpy(p, (uint32_t[]){(uint32_t)(x)}, 4), p += 4)
#define PS(s) (P16(sizeof s), memcpy(p, s, sizeof s), p += sizeof s)
      P32(0); P32(0); PS("Dev"); PS("V"); PS("D"); PS("1"); PS("S"); PS("test:none"); P16(0); P32(0); P16(nz[v]);
      for (int z = 0; z < nz[v]; z++) { PS("Z"); P32(0); P32(0); P32(v == 1); P32(cnts[v][z % 3]); P16(0); P16(0); }
      P16(0); P16(cnts[v][0] + cnts[v][1] + cnts[v][2]);
      assert(p - b <= (int)sizeof b);
      int r = parse_ctrl(&t, INVALID_SOCKET, 0, b, (uint32_t)(p - b), 4);
      if (v == 2) assert(r == 60 && t.nitems == 2); else assert(r == 0 && t.nitems == 0);
    }
    for (int k = 0; k < t.nitems; k++) free_item(&t.items[k]);
    free(t.items); free(t.ctrls);
  }
  DeleteFileW(f); puts("OK");
}
