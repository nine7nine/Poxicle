/* poxicle.c — simulation core (toolkit/GL/Wayland-free).
 *
 * Ported from Chiguiro's edge engine (kgx-edge-draw.c / kgx-edge-burst.c /
 * kgx-particle.c), simplified to a single full-surface emitter: there is no
 * per-side widget split here, so every block is emitted directly. Output is a
 * flat PoxInstance[] for any renderer backend. Time is advanced via dt (the host
 * frame delta); all scheduling is in engine-local seconds.
 */
#include "poxicle.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define POX_MAX_BURSTS 8
#define POX_BASE_SEG   200.0   /* tail base length, px (matches BASE_OVERSCROLL_SEG) */

/* Clean starts and finishes. An animation never pops on or off mid-flight:
 *  - (re)starting waits a short per-engine lead-in, then begins at the TOP of a
 *    pass with the master gain fading up from zero (never mid-pass);
 *  - winding down (pox_engine_finish) starts nothing new and lets what is in
 *    flight play out, fading to zero where the motion itself doesn't;
 *  - every burst ramps in/out over the edges of its life whatever the tunables. */
#define POX_LEAD_MIN_S    0.05   /* shortest wait before a (re)started pass begins */
#define POX_LEAD_SPREAD_S 0.60   /* + seed_phase * this, so independent engines de-sync */
#define POX_FADE_IN_S     0.30   /* master gain ramp-up when a pass (re)starts */
#define POX_FADE_OUT_S    0.30   /* master gain glide to zero at the end of a wind-down */
#define POX_FADE_CONT_S   0.60   /* wind-down length for kinds that loop with no clean end */
#define POX_BURST_IN      0.08   /* burst life-guard ramps, as fractions of its life */
#define POX_BURST_OUT     0.15
#define POX_MAX_DT_S      0.10   /* a longer frame gap means the host was idle — don't leap */

typedef struct {
  double      progress;    /* -1 inactive, else 0..1 eased */
  double      raw;         /* linear 0..1 life (progress is eased from it) */
  double      head;        /* perimeter position, px */
  PoxColor    color;
  double      due_s;       /* scheduled fire time (0 = none) */
  double      start_s;     /* 0 = inactive */
  double      duration_s;
  PoxTunables tune;        /* snapshot at fire time */
} PoxBurst;

struct PoxEngine {
  int         width, height, scale;
  double      perim;
  int         corner_top, corner_bottom;  /* corner rounding radii, px (0 = square) */
  int         edge_mask;       /* which edges emit: bit0 top, 1 right, 2 bottom, 3 left (0xF = all) */

  PoxTunables tune;            /* global / ambient stream */

  int         ambient;         /* auto-fire bursts (runtime: a wind-down switches it off) */
  int         want_ambient;    /* configured auto-fire (set_ambient / set_kind); restored on (re)start */
  double      ambient_due_s;
  int         burst_count;     /* ambient fan: slots [0, burst_count) */
  double      burst_spread;

  PoxBurst    bursts[POX_MAX_BURSTS];

  int         os_edge;         /* overscroll edge, -1 = none */
  double      os_progress;     /* <0 = clear */
  PoxColor    os_color;
  double      os_start_s;      /* >0 = self-animating timeline active */
  double      os_duration_s;

  PoxColor    palette[POX_PALETTE_MAX];  /* ambient/fireworks burst colours */
  int         palette_n;       /* 0 => use the built-in muted default */

  /* Colour selection state so palette colours don't repeat back-to-back or always
   * appear in the same order. Bursts (ambient/fireworks) deal from a shuffle bag;
   * geometric presets index a per-cycle shuffled permutation (reshuffled each loop). */
  uint8_t     pal_bag[POX_PALETTE_MAX];  /* shuffled deal order for bursts */
  int         pal_bag_pos;               /* next slot to deal; >= pal_bag_n = exhausted */
  int         pal_bag_n;                 /* palette size the current bag was built for */
  int         pal_last;                  /* last index dealt (-1 = none) — anti-repeat */
  uint8_t     pal_perm[POX_PALETTE_MAX]; /* per-cycle permutation for geometric presets */

  int         kind;            /* PoxKind: emission pattern */
  int         reverse;         /* geometric kinds: current travel direction (0/1) */
  int         reverse_mode;    /* 0 fwd, 1 rev, 2 loop (alternate each cycle) */
  double      proc_progress;   /* geometric timeline, -1 = inactive */
  double      proc_start_s;
  double      proc_duration_s;
  int         proc_linear;     /* linear vs ease-out-cubic progress */
  PoxColor    proc_color;      /* solid tint for geometric / scroll kinds (palette "Solid") */
  PoxTunables proc_tune;       /* tunables snapshot taken at set_kind time */
  int         proc_cycle;      /* loop counter; advances the palette colour per cycle */

  /* Clean start / finish (see POX_FADE_* and pox_engine_start/finish/resume). */
  double      gain;            /* master presence, linear 0..1; alpha *= smoothstep(gain) */
  double      gain_hold_s;     /* gain holds until now >= this (the pass lead-in) */
  int         finishing;       /* winding down: start nothing new; idle from fin_end_s */
  int         fin_fade;        /* glide the gain to 0 over the wind-down's last POX_FADE_OUT_S */
  double      fin_end_s;

  double      now_s;           /* engine clock; starts at 1 s so a time of 0 always means "none" */
  uint32_t    rng;
  double      seed_phase;      /* per-engine phase in [0,1) so independent engines de-sync (0 = legacy) */
};

/* ---- small PRNG (no glib) ---- */
static uint32_t rnd(PoxEngine *e)
{
  uint32_t x = e->rng;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  e->rng = x ? x : 0x1234567u;
  return e->rng;
}
static double rnd01(PoxEngine *e) { return (rnd(e) >> 8) * (1.0 / 16777216.0); }
static int rnd_range(PoxEngine *e, int lo, int hi)
{ return hi <= lo ? lo : lo + (int) (rnd(e) % (uint32_t) (hi - lo)); }

/* ---- colour palettes ---------------------------------------------------- */
/* Built-in burst palettes for ambient/fireworks. Index 0 ("Muted") is the
 * historical default, so an engine on the default palette looks unchanged.
 * Ordered loosely by family (muted, warm, cool, green, vibrant, pastel, mono)
 * so the configurator dropdown reads in coherent groups. */
typedef struct { const char *name; PoxColor cols[POX_PALETTE_MAX]; int n; } PoxPalette;

static const PoxPalette POX_BUILTIN_PALETTES[] = {
  { "Muted",     { {0.85f,0.40f,0.75f,1}, {0.40f,0.60f,0.90f,1},
                   {0.40f,0.80f,0.50f,1}, {0.95f,0.65f,0.35f,1} }, 4 },
  { "Sunset",    { {1.00f,0.42f,0.42f,1}, {0.93f,0.35f,0.44f,1}, {0.95f,0.62f,0.30f,1},
                   {0.98f,0.78f,0.31f,1}, {0.77f,0.27f,0.21f,1} }, 5 },
  { "Ember",     { {0.42f,0.02f,0.06f,1}, {0.62f,0.01f,0.03f,1}, {0.82f,0.00f,0.00f,1},
                   {0.91f,0.36f,0.02f,1}, {0.98f,0.64f,0.03f,1} }, 5 },
  { "Autumn",    { {0.35f,0.18f,0.05f,1}, {0.50f,0.31f,0.14f,1}, {0.58f,0.40f,0.22f,1},
                   {0.65f,0.54f,0.39f,1}, {0.71f,0.68f,0.56f,1} }, 5 },
  { "Ocean",     { {0.00f,0.19f,0.29f,1}, {0.00f,0.47f,0.71f,1}, {0.00f,0.71f,0.85f,1},
                   {0.56f,0.88f,0.94f,1}, {0.79f,0.94f,0.97f,1} }, 5 },
  { "Glacier",   { {0.17f,0.49f,0.63f,1}, {0.27f,0.56f,0.69f,1}, {0.38f,0.65f,0.76f,1},
                   {0.54f,0.76f,0.85f,1}, {0.66f,0.84f,0.90f,1} }, 5 },
  { "Twilight",  { {0.14f,0.05f,0.30f,1}, {0.24f,0.04f,0.42f,1}, {0.35f,0.09f,0.60f,1},
                   {0.48f,0.17f,0.75f,1}, {0.62f,0.31f,0.87f,1} }, 5 },
  { "Forest",    { {0.03f,0.11f,0.08f,1}, {0.11f,0.26f,0.20f,1}, {0.18f,0.42f,0.31f,1},
                   {0.25f,0.57f,0.42f,1}, {0.45f,0.78f,0.62f,1} }, 5 },
  { "Moss",      { {0.20f,0.31f,0.25f,1}, {0.23f,0.35f,0.25f,1}, {0.35f,0.50f,0.34f,1},
                   {0.64f,0.69f,0.54f,1}, {0.85f,0.84f,0.80f,1} }, 5 },
  { "Neon",      { {1.00f,0.00f,0.43f,1}, {0.98f,0.34f,0.03f,1}, {1.00f,0.75f,0.04f,1},
                   {0.51f,0.22f,0.93f,1}, {0.23f,0.53f,1.00f,1} }, 5 },
  { "Pop",       { {0.98f,0.25f,0.27f,1}, {0.95f,0.45f,0.17f,1}, {0.97f,0.59f,0.12f,1},
                   {0.56f,0.75f,0.43f,1}, {0.26f,0.67f,0.55f,1} }, 5 },
  { "Candy",     { {1.00f,0.36f,0.56f,1}, {1.00f,0.59f,0.72f,1}, {1.00f,0.70f,0.78f,1},
                   {1.00f,0.78f,0.87f,1}, {0.80f,0.71f,0.86f,1} }, 5 },
  { "Rainbow",   { {0.91f,0.12f,0.18f,1}, {0.99f,0.55f,0.10f,1}, {0.98f,0.82f,0.16f,1},
                   {0.18f,0.71f,0.34f,1}, {0.16f,0.45f,0.80f,1}, {0.60f,0.20f,0.72f,1} }, 6 },
  { "Bloom",     { {0.80f,0.71f,0.86f,1}, {1.00f,0.78f,0.87f,1}, {1.00f,0.69f,0.80f,1},
                   {0.74f,0.88f,1.00f,1}, {0.64f,0.82f,1.00f,1} }, 5 },
  { "Sorbet",    { {0.98f,0.97f,0.80f,1}, {0.99f,0.89f,0.81f,1}, {1.00f,0.81f,0.82f,1},
                   {0.95f,0.75f,0.91f,1}, {0.81f,0.73f,0.94f,1} }, 5 },
  { "Mono Blue", { {0.01f,0.02f,0.37f,1}, {0.01f,0.24f,0.54f,1}, {0.00f,0.47f,0.71f,1},
                   {0.00f,0.59f,0.78f,1}, {0.28f,0.79f,0.89f,1} }, 5 },
  { "Mono Pink", { {0.35f,0.05f,0.13f,1}, {0.50f,0.06f,0.18f,1}, {0.64f,0.07f,0.24f,1},
                   {0.79f,0.09f,0.29f,1}, {1.00f,0.30f,0.43f,1} }, 5 },
  /* Flowing-gradient additions — vivid 2-3 colour gradients sampled into smooth
   * 5-stops, each anchored by a dark tone so they read well on dark windows
   * (the colours blend into each other rather than fighting). Appended (not
   * slotted into the family groups above) so existing stored ids stay stable. */
  { "Verdant",   { {0.68f,0.88f,0.58f,1}, {0.40f,0.82f,0.62f,1}, {0.24f,0.58f,0.66f,1},
                   {0.34f,0.36f,0.55f,1}, {0.30f,0.22f,0.38f,1} }, 5 },
  { "Meadow",    { {0.23f,0.20f,0.38f,1}, {0.31f,0.35f,0.50f,1}, {0.45f,0.56f,0.49f,1},
                   {0.64f,0.76f,0.50f,1}, {0.95f,0.95f,0.62f,1} }, 5 },
  { "Orchid",    { {0.29f,0.10f,0.36f,1}, {0.55f,0.22f,0.56f,1}, {0.79f,0.42f,0.79f,1},
                   {0.93f,0.57f,0.76f,1}, {1.00f,0.63f,0.56f,1} }, 5 },
  { "Spectra",   { {0.06f,0.50f,0.69f,1}, {0.13f,0.30f,0.45f,1}, {0.19f,0.19f,0.38f,1},
                   {0.52f,0.24f,0.53f,1}, {0.79f,0.27f,0.61f,1} }, 5 },
  { "Marigold",  { {0.93f,0.69f,0.31f,1}, {0.82f,0.31f,0.37f,1}, {0.06f,0.49f,0.55f,1},
                   {0.20f,0.40f,0.60f,1}, {0.03f,0.25f,0.37f,1} }, 5 },
  { "Aurora",    { {0.05f,0.20f,0.32f,1}, {0.07f,0.42f,0.55f,1}, {0.18f,0.66f,0.62f,1},
                   {0.46f,0.82f,0.55f,1}, {0.80f,0.92f,0.50f,1} }, 5 },
  { "Nebula",    { {0.10f,0.12f,0.30f,1}, {0.30f,0.18f,0.52f,1}, {0.56f,0.22f,0.62f,1},
                   {0.82f,0.28f,0.62f,1}, {0.98f,0.50f,0.66f,1} }, 5 },
  { "Sunfall",   { {0.20f,0.06f,0.22f,1}, {0.55f,0.13f,0.28f,1}, {0.85f,0.32f,0.24f,1},
                   {0.96f,0.58f,0.24f,1}, {0.99f,0.82f,0.42f,1} }, 5 },
};
static const int POX_BUILTIN_PALETTE_N =
    (int) (sizeof POX_BUILTIN_PALETTES / sizeof POX_BUILTIN_PALETTES[0]);

int pox_palette_count(void) { return POX_BUILTIN_PALETTE_N; }

const char *pox_palette_name(int id)
{
  return (id >= 0 && id < POX_BUILTIN_PALETTE_N) ? POX_BUILTIN_PALETTES[id].name : NULL;
}

int pox_palette_colors(int id, PoxColor *out, int max)
{
  if (id < 0 || id >= POX_BUILTIN_PALETTE_N || !out || max <= 0) return 0;
  int n = POX_BUILTIN_PALETTES[id].n;
  if (n > max) n = max;
  for (int i = 0; i < n; i++) out[i] = POX_BUILTIN_PALETTES[id].cols[i];
  return n;
}

/* Fisher-Yates shuffle of [0,n) into dst using the engine RNG. When `avoid` is a
 * valid index and n > 1, guarantee dst[0] != avoid so a fresh deal can't lead with
 * the colour that was just used (no back-to-back repeat across a reshuffle). */
static void pal_shuffle(PoxEngine *e, uint8_t *dst, int n, int avoid)
{
  for (int i = 0; i < n; i++) dst[i] = (uint8_t) i;
  for (int i = n - 1; i > 0; i--) {
    int j = (int) (rnd(e) % (uint32_t) (i + 1));
    uint8_t t = dst[i]; dst[i] = dst[j]; dst[j] = t;
  }
  if (avoid >= 0 && n > 1 && dst[0] == (uint8_t) avoid) {
    uint8_t t = dst[0]; dst[0] = dst[1]; dst[1] = t;
  }
}

/* Deal the next palette index from the shuffle bag: every colour is used once
 * before any repeats, each fresh deal is reshuffled, and a deal never leads with
 * the previous colour. Replaces a plain rnd()%n, which clustered and repeated. */
static int pal_draw(PoxEngine *e, int n)
{
  if (n <= 1) return 0;
  if (e->pal_bag_n != n || e->pal_bag_pos >= n) {
    pal_shuffle(e, e->pal_bag, n, e->pal_bag_n == n ? e->pal_last : -1);
    e->pal_bag_pos = 0;
    e->pal_bag_n   = n;
  }
  int idx = e->pal_bag[e->pal_bag_pos++];
  e->pal_last = idx;
  return idx;
}

/* Reshuffle the per-cycle palette permutation the geometric presets index through,
 * so a preset's colours vary each loop instead of marching 0,1,2,3,… every cycle. */
static void preset_reshuffle(PoxEngine *e)
{
  if (e->palette_n > 1)
    pal_shuffle(e, e->pal_perm, e->palette_n, e->pal_perm[e->palette_n - 1]);
}

/* Pick the next burst colour: deal from the engine's active palette, or from the
 * built-in Muted set when none has been assigned (palette_n == 0). */
static PoxColor burst_palette_color(PoxEngine *e)
{
  if (e->palette_n > 0)
    return e->palette[pal_draw(e, e->palette_n)];
  return POX_BUILTIN_PALETTES[0].cols[pal_draw(e, POX_BUILTIN_PALETTES[0].n)];
}

/* Pick a palette colour for a geometric/scroll preset segment. `key` selects the
 * colour deterministically (per-segment index for multi-arm kinds, per-cycle for
 * single-arm) so the look is stable frame-to-frame, not strobing. The "Solid"
 * opt-out resolves to a 1-colour palette upstream, so it lands here and returns
 * that single colour; `fallback` covers the no-palette-assigned case. */
static PoxColor preset_palette_color(const PoxEngine *e, int key, PoxColor fallback)
{
  if (e->palette_n > 0)
    return e->palette[e->pal_perm[((unsigned) key) % (unsigned) e->palette_n]];
  return fallback;
}

/* ---- envelopes (ported) ---- */
static float pox_envelope(double t, double attack, double release, int curve)
{
  float lin;
  if (attack > 0.0 && t < attack) {
    lin = (float) (t / attack);
    if (curve == 1) return sqrtf(lin);
    if (curve == 3) return lin * lin;
    return lin;
  }
  if (release > 0.0 && t > 1.0 - release) {
    lin = (float) ((1.0 - t) / release);
    if (curve == 1) return sqrtf(lin);
    if (curve == 3) return lin * lin;
    return lin;
  }
  return 1.0f;
}

static double smooth01(double x)
{
  if (x <= 0.0) return 0.0;
  if (x >= 1.0) return 1.0;
  return x * x * (3.0 - 2.0 * x);
}

/* Kinds driven by the looping proc_* timeline. */
static int kind_is_geometric(int kind)
{
  switch (kind) {
  case POX_KIND_CORNERS:  case POX_KIND_PULSE_OUT: case POX_KIND_ROTATE:
  case POX_KIND_PING_PONG: case POX_KIND_LASER:    case POX_KIND_TRACER:
  case POX_KIND_COMET:    case POX_KIND_SPINNER:   case POX_KIND_RIPPLE:
  case POX_KIND_CHARGE:   case POX_KIND_SPREAD:    case POX_KIND_RADAR:
  case POX_KIND_COUNTERSPIN: case POX_KIND_SNAKE:  case POX_KIND_BREATHE:
  case POX_KIND_STROBE:   case POX_KIND_FIREFLIES:
    return 1;
  default:
    return 0;
  }
}

/* Geometric kinds whose pass has a real end — the motion completes (arms meet,
 * bolts land, the arc shrinks away) — so a wind-down lets the current pass play
 * out. The rest (laps, whole-ring glows, ping-pong) loop seamlessly with no end
 * point, so a wind-down keeps them moving while they fade. */
static int kind_has_pass_end(int kind)
{
  switch (kind) {
  case POX_KIND_CORNERS: case POX_KIND_PULSE_OUT: case POX_KIND_ROTATE:
  case POX_KIND_RIPPLE:  case POX_KIND_CHARGE:    case POX_KIND_SPREAD:
  case POX_KIND_LASER:   case POX_KIND_SPINNER:
    return 1;
  default:
    return 0;
  }
}

/* ...and of those, whose pass end already fades to nothing by itself: charge,
 * spread and laser have built-in end fades; the envelope-driven ones only when
 * their release is non-zero. Anything else gets the master gain glide. */
static int pass_end_self_fades(const PoxEngine *e)
{
  switch (e->kind) {
  case POX_KIND_CHARGE: case POX_KIND_SPREAD: case POX_KIND_LASER:
    return 1;
  case POX_KIND_CORNERS: case POX_KIND_PULSE_OUT: case POX_KIND_ROTATE:
  case POX_KIND_RIPPLE:
    return e->proc_tune.env_release > 0.01f;
  default:
    return 0;
  }
}

void pox_tunables_default(PoxTunables *t)
{
  t->speed            = 1.0f;
  t->thickness        = 10;
  t->tail_length      = 1.0f;
  t->pulse_depth      = 0.3f;
  t->pulse_speed      = 1.5f;
  t->env_attack       = 0.12f;
  t->env_release      = 0.20f;
  t->env_curve        = 2;
  t->release_mode     = POX_RELEASE_UNIFORM;
  t->shape            = POX_SHAPE_TRIANGLE;   /* matches Chiguiro's default edge-shape */
  t->gap              = 0;                     /* gapped → distinct particles */
  t->thk_attack       = 0.0f;
  t->thk_release      = 0.0f;
  t->thk_curve        = 2;
  t->thk_release_mode = POX_RELEASE_UNIFORM;
}

/* ---- presets: canonical seed tunables + name->kind -----------------------
 * The single source of truth (was duplicated in the configurator's pox-io.c and
 * the KWin effect's poxconfig.cpp). Seed field order matches PoxTunables. */
typedef struct { const char *name; PoxKind kind; PoxTunables tune; } PoxPresetDef;

static const PoxPresetDef POX_PRESETS[] = {
  { "ambient",      POX_KIND_AMBIENT,     { 0.3f, 30, 0.9f, 1.0f,  2.1f, 0.2f,  0.5f,  1, 0, 0, 0, 0.5f,  0.0f, 3, 0 } },
  { "corners",      POX_KIND_CORNERS,     { 1.1f, 20, 0.9f, 0.5f,  0.8f, 0.2f,  0.3f,  2, 0, 0, 0, 0.0f,  0.0f, 2, 0 } },
  { "fireworks",    POX_KIND_FIREWORKS,   { 1.4f, 20, 0.9f, 0.65f, 0.9f, 0.2f,  0.3f,  2, 1, 0, 0, 0.4f,  0.0f, 2, 0 } },
  { "ping-pong",    POX_KIND_PING_PONG,   { 0.5f, 20, 0.1f, 0.45f, 0.8f, 0.0f,  0.0f,  2, 0, 1, 0, 0.0f,  0.0f, 2, 0 } },
  { "pulse-out",    POX_KIND_PULSE_OUT,   { 1.0f, 20, 0.9f, 0.5f,  0.8f, 0.0f,  0.1f,  2, 1, 0, 0, 0.5f,  0.0f, 2, 0 } },
  { "rotate",       POX_KIND_ROTATE,      { 1.5f, 20, 0.9f, 0.5f,  0.8f, 0.2f,  0.3f,  2, 0, 0, 0, 0.15f, 0.3f, 2, 0 } },
  { "laser",        POX_KIND_LASER,       { 2.5f,  8, 0.4f, 0.0f,  0.5f, 0.0f,  0.1f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "tracer",       POX_KIND_TRACER,      { 1.2f, 12, 0.5f, 0.2f,  0.8f, 0.1f,  0.2f,  2, 0, 0, 0, 0.0f,  0.0f, 2, 0 } },
  { "comet",        POX_KIND_COMET,       { 0.8f, 16, 1.5f, 0.3f,  0.8f, 0.1f,  0.2f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "spinner",      POX_KIND_SPINNER,     { 1.3f, 14, 0.9f, 0.2f,  0.8f, 0.1f,  0.2f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "ripple",       POX_KIND_RIPPLE,      { 1.0f, 14, 0.6f, 0.3f,  0.8f, 0.15f, 0.3f,  2, 0, 1, 1, 0.0f,  0.0f, 2, 0 } },
  { "charge",       POX_KIND_CHARGE,      { 1.0f, 16, 0.6f, 0.3f,  0.8f, 0.15f, 0.3f,  2, 0, 1, 1, 0.0f,  0.0f, 2, 0 } },
  { "spread",       POX_KIND_SPREAD,      { 2.0f, 10, 0.4f, 0.0f,  0.5f, 0.0f,  0.1f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "radar",        POX_KIND_RADAR,       { 1.0f, 14, 1.2f, 0.2f,  0.8f, 0.1f,  0.2f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "counter-spin", POX_KIND_COUNTERSPIN, { 1.1f, 12, 0.8f, 0.2f,  0.8f, 0.1f,  0.2f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "snake",        POX_KIND_SNAKE,       { 1.0f, 16, 1.0f, 0.1f,  0.5f, 0.0f,  0.1f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "breathe",      POX_KIND_BREATHE,     { 0.5f, 22, 0.9f, 0.0f,  0.5f, 0.0f,  0.0f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "strobe",       POX_KIND_STROBE,      { 1.2f, 20, 0.9f, 0.0f,  0.5f, 0.0f,  0.0f,  2, 0, 0, 1, 0.0f,  0.0f, 2, 0 } },
  { "fireflies",    POX_KIND_FIREFLIES,   { 0.7f, 12, 0.3f, 0.0f,  0.5f, 0.0f,  0.0f,  2, 0, 1, 0, 0.0f,  0.0f, 2, 0 } },
};
static const int POX_PRESET_N = (int) (sizeof POX_PRESETS / sizeof POX_PRESETS[0]);

/* "none" is an app state (disabled), not a selectable preset, so it is not in the
 * list above, but its seed is resolvable by name. */
static const PoxPresetDef POX_PRESET_NONE =
  { "none", POX_KIND_NONE, { 0.7f, 6, 0.7f, 0.0f, 0.3f, 0.2f, 0.05f, 2, 1, 3, 0, 0.0f, 0.0f, 2, 0 } };

static const PoxPresetDef *find_preset(const char *name)
{
  if (!name) return NULL;
  if (strcmp(name, "none") == 0) return &POX_PRESET_NONE;
  for (int i = 0; i < POX_PRESET_N; i++)
    if (strcmp(name, POX_PRESETS[i].name) == 0) return &POX_PRESETS[i];
  return NULL;
}

int pox_preset_count(void) { return POX_PRESET_N; }

const char *pox_preset_name(int id)
{
  return (id >= 0 && id < POX_PRESET_N) ? POX_PRESETS[id].name : NULL;
}

int pox_preset_tunables(const char *name, PoxTunables *out)
{
  const PoxPresetDef *d = find_preset(name);
  if (!d || !out) return 0;
  *out = d->tune;
  return 1;
}

PoxKind pox_kind_for_preset(const char *name)
{
  const PoxPresetDef *d = find_preset(name);
  return d ? d->kind : POX_KIND_AMBIENT;   /* unknown -> ambient (historical fallback) */
}

/* Map a perimeter position `d` (px, 0..2(w+h) clockwise from the top-left) to a
 * block's top-left (px,py) of size `bb`, hugging the inside edge, plus the
 * triangle facing angle. The square-corner mapping — the historical behaviour.
 * Each edge's parameterisation runs a block past its far corner, so a block
 * straddling a turn pokes outside the rect; clamp it fully inside [0,w-bb] x
 * [0,h-bb] (this single full-surface overlay has no per-side clip to do it for us). */
static void block_at(double w, double h, double d, float bb, int trail_dir,
                     float *out_px, float *out_py, float *out_tri)
{
  float px, py, tri;
  if (d < w)            { px = (float) d;                       py = 0.0f;            tri = (trail_dir == -1) ? 0.0f   : 180.0f; }
  else if (d < w + h)   { px = (float) (w - bb);                py = (float)(d - w);  tri = (trail_dir == -1) ? 90.0f  : 270.0f; }
  else if (d < 2*w + h) { px = (float)(w - (d - w - h) - bb);   py = (float)(h - bb); tri = (trail_dir == -1) ? 180.0f : 0.0f;   }
  else                  { px = 0.0f;                            py = (float)(h - (d - 2*w - h) - bb); tri = (trail_dir == -1) ? 270.0f : 90.0f; }

  float max_x = (float) w - bb, max_y = (float) h - bb;
  if (max_x < 0.0f) max_x = 0.0f;
  if (max_y < 0.0f) max_y = 0.0f;
  if (px < 0.0f) px = 0.0f; else if (px > max_x) px = max_x;
  if (py < 0.0f) py = 0.0f; else if (py > max_y) py = max_y;

  *out_px = px; *out_py = py; *out_tri = tri;
}

/* As block_at, but rounds the corners. Within `r` perimeter-px of a corner the
 * block follows a quadratic Bézier from the straight run, through the sharp corner
 * point, to the next straight run — the curve's endpoints coincide with the square
 * mapping, so the straight edges are untouched and there's no seam where the arc
 * meets them. `r_top` rounds the two top (y=0) corners, `r_bot` the two bottom
 * (y=h) corners. r==0 => square (the historical path, bit-for-bit). */
static void block_at_rounded(double w, double h, double d, float bb, int trail_dir,
                             float r_top, float r_bot,
                             float *out_px, float *out_py, float *out_tri)
{
  double perim = 2.0 * (w + h);
  d = fmod(d + perim, perim);

  /* Cap each radius at half the shorter side so two corners can't claim the same
   * edge and arcs never overlap (the host clamps too, this is belt-and-braces). */
  float rmax = 0.5f * (float) (w < h ? w : h);
  if (r_top > rmax) r_top = rmax;
  if (r_top < 0.0f) r_top = 0.0f;
  if (r_bot > rmax) r_bot = rmax;
  if (r_bot < 0.0f) r_bot = 0.0f;

  const double land[4] = { 0.0, w, w + h, 2.0 * w + h };  /* TL, TR, BR, BL corners */
  const float  rad[4]  = { r_top, r_top, r_bot, r_bot };

  for (int c = 0; c < 4; c++) {
    double r = rad[c];
    if (r <= 0.0) continue;

    double u;
    if (c == 0) {                       /* top-left: zone wraps the 0/perim seam */
      if (d <= r)               u = (d + r) / (2.0 * r);
      else if (d >= perim - r)  u = (d - (perim - r)) / (2.0 * r);
      else continue;
    } else {
      if (d < land[c] - r || d > land[c] + r) continue;
      u = (d - (land[c] - r)) / (2.0 * r);
    }

    /* Sample the square mapping at the corner's entry / sharp point / exit; the
     * entry of the top-left corner sits a radius back along the left edge. */
    double d0 = (c == 0) ? perim - r : land[c] - r;
    float p0x, p0y, p0t, p1x, p1y, p1t, p2x, p2y, p2t;
    block_at(w, h, d0,           bb, trail_dir, &p0x, &p0y, &p0t);
    block_at(w, h, land[c],      bb, trail_dir, &p1x, &p1y, &p1t);
    block_at(w, h, land[c] + r,  bb, trail_dir, &p2x, &p2y, &p2t);

    float fu = (float) u, mu = 1.0f - fu;
    float a0 = mu * mu, a1 = 2.0f * mu * fu, a2 = fu * fu;
    *out_px  = a0 * p0x + a1 * p1x + a2 * p2x;
    *out_py  = a0 * p0y + a1 * p1y + a2 * p2y;
    *out_tri = p0t + fu * 90.0f;        /* the block turns 90° across the corner */
    return;
  }

  block_at(w, h, d, bb, trail_dir, out_px, out_py, out_tri);
}

/* ---- one trailing segment → instances (ported from kgx_edge_draw_segment,
 * minus the four-widget side cull: this surface covers the whole perimeter) ---- */
static void emit_segment(PoxEngine *e, PoxInstance *out, size_t *count, size_t cap,
                         double head_d, double seg_len, float alpha, PoxColor color,
                         int trail_dir, const PoxTunables *tune, double phase)
{
  double w = e->width, h = e->height, perim = e->perim;
  double base_blk = (double) tune->thickness;
  double blk = base_blk;
  float thk_attack_env = 1.0f, thk_release_factor = 0.0f;

  if (tune->thk_attack > 0.0)
    thk_attack_env = pox_envelope(phase, tune->thk_attack, 0.0, tune->thk_curve);

  if (tune->thk_release_mode == POX_RELEASE_RETRACT) {
    blk *= pox_envelope(phase, tune->thk_attack, tune->thk_release, tune->thk_curve);
  } else {
    blk *= thk_attack_env;
    if ((tune->thk_release_mode == POX_RELEASE_SPREAD ||
         tune->thk_release_mode == POX_RELEASE_GROW ||
         tune->thk_release_mode == POX_RELEASE_ALL) &&
        tune->thk_release > 0.0 && phase > 1.0 - tune->thk_release)
      thk_release_factor = (float) ((phase - (1.0 - tune->thk_release)) / tune->thk_release);
  }
  if (blk < 1.0) blk = 1.0;

  double gap = tune->gap ? 0.0 : base_blk;
  if (tune->release_mode == POX_RELEASE_SPREAD &&
      tune->env_release > 0.0 && phase > 1.0 - tune->env_release) {
    double rt = (phase - (1.0 - tune->env_release)) / tune->env_release;
    gap *= (1.0 + rt * 3.0);
  }

  double step = blk + gap;
  int blocks = (int) (seg_len / step);
  if (blocks < 1) blocks = 1;
  /* Cap a tail at one full perimeter's worth of blocks. A tail longer than the
   * ring can't read as "longer" — it just wraps and re-overlaps the same pixels
   * (no visible gain), yet those extra blocks still spend the per-tick draw
   * budget. With a long tail + thin blocks that budget used to overflow, so
   * emit_segment hit `*count >= cap` and truncated a tail mid-segment — the "odd
   * short particle". emit_kind already clamps its segments (clamped_seg); this
   * gives the ambient/fireworks burst path an equivalent, look-preserving bound
   * (a tail up to one full ring is unchanged; only the invisible overlap is cut). */
  int ring_blocks = (int) (perim / step);
  if (ring_blocks >= 1 && blocks > ring_blocks) blocks = ring_blocks;

  double d = fmod(head_d + perim, perim);
  double delta = trail_dir * step;
  float inv_blocks = 1.0f / (float) (blocks > 1 ? blocks - 1 : 1);
  float phase_offset = (float) (phase * 40.0 * tune->pulse_speed);

  for (int s = 0; s < blocks; s++) {
    if (*count >= cap) break;
    if (s > 0) { d += delta; if (d >= perim) d -= perim; if (d < 0.0) d += perim; }

    /* Edge mask: skip blocks whose perimeter position lands on a disabled edge
     * (classified from the raw, pre-rounding position). 0xF (default) costs
     * nothing here and keeps the full ring. Used for panels, where the edges
     * flush against the screen border carry no particles. */
    if (e->edge_mask != 0xF) {
      double dd = fmod(d + perim, perim);
      int ei = (dd < w) ? 0 : (dd < w + h) ? 1 : (dd < 2 * w + h) ? 2 : 3;
      if (!(e->edge_mask & (1 << ei)))
        continue;
    }

    float t = (float) s * inv_blocks;
    double block_blk = blk;
    if (thk_release_factor > 0.0f) {
      if (tune->thk_release_mode == POX_RELEASE_ALL)
        block_blk = blk * (1.0 - (double) thk_release_factor);
      else if (tune->thk_release_mode == POX_RELEASE_GROW)
        block_blk = blk * (1.0 + (double) (t * thk_release_factor));
      else
        block_blk = blk * (1.0 - (double) (t * thk_release_factor));
      if (block_blk < 1.0) block_blk = 1.0;
    }

    float bb = (float) block_blk;
    float px, py, tri;
    block_at_rounded(w, h, d, bb, trail_dir,
                     (float) e->corner_top, (float) e->corner_bottom, &px, &py, &tri);

    float a = alpha * (1.0f - 0.7f * t);
    if (s > 0 && tune->pulse_depth > 0.0) {
      float intensity = t * (float) tune->pulse_depth;
      float pulse = 1.0f - intensity + intensity * sinf((float) s * 1.2f - phase_offset);
      a *= pulse;
    }

    PoxInstance *in = &out[(*count)++];
    in->x = px; in->y = py; in->size = bb;
    in->angle = (tune->shape == POX_SHAPE_TRIANGLE) ? tri : 0.0f;
    in->shape = tune->shape;
    in->color = color;
    in->color.a = a;
  }
}

/* A burst emits two segments spreading out from its head — or, when the engine
 * is reversed (ambient/fireworks "reverse"), imploding: the two segments start
 * spread apart and converge to the head point, shrinking as they meet. Driven by
 * running the spread parameter backwards (bp = 1 - p); when not reversed bp == p,
 * so the outward behaviour is unchanged. Ported from Chiguiro's fireworks-implode
 * (kgx-edge.c), extended to ambient too since both share this burst path here. */
static void emit_burst(PoxEngine *e, const PoxBurst *b,
                       PoxInstance *out, size_t *count, size_t cap)
{
  const PoxTunables *tt = &b->tune;
  int    implode = e->reverse;
  double p  = b->progress;
  double bp = implode ? 1.0 - p : p;
  float  b_env  = implode
                ? pox_envelope(bp, 0.0, 0.02, 2)
                : pox_envelope(p, tt->env_attack, tt->env_release, tt->env_curve);
  double seg_env = pox_envelope(bp, tt->env_attack, 0.0, tt->env_curve);
  double seg    = POX_BASE_SEG * tt->tail_length * 2.0 * seg_env;
  /* Life guard: whatever the tunables say (zero attack/release, or implode, which
   * otherwise ends at full alpha), a burst ramps in and out over the edges of its
   * life instead of popping on or off. */
  float  life   = (float) (smooth01(b->raw / POX_BURST_IN) *
                           smooth01((1.0 - b->raw) / POX_BURST_OUT));
  float  a      = b_env * life * 0.5f;
  double spread = seg * 3.0 * bp;
  double lh = fmod(b->head - spread + e->perim, e->perim);
  double rh = fmod(b->head + spread, e->perim);
  int    l_trail = implode ? -1 : +1;
  int    r_trail = implode ? +1 : -1;

  emit_segment(e, out, count, cap, lh, seg, a, b->color, l_trail, tt, p);
  emit_segment(e, out, count, cap, rh, seg, a, b->color, r_trail, tt, p);
}

/* ---- burst lifecycle ---- */
static int burst_active(const PoxBurst *b)
{ return b->start_s > 0.0 || b->due_s > 0.0 || b->progress >= 0.0; }

static void burst_begin(PoxEngine *e, int i, double head, PoxColor c)
{
  PoxBurst *b = &e->bursts[i];
  double spd = e->tune.speed > 0.0f ? e->tune.speed : 1.0;
  b->due_s = 0.0;
  b->head = head;
  b->color = c;
  b->tune = e->tune;
  b->duration_s = 0.8 / spd;
  b->start_s = e->now_s;
  b->progress = 0.0;
  b->raw = 0.0;
}

static void ambient_schedule(PoxEngine *e)
{
  if (e->ambient_due_s > 0.0 || !e->ambient) return;
  double spd = e->tune.speed > 0.0f ? e->tune.speed : 1.0;
  int lo = (int) (600 * e->burst_spread / spd);
  int hi = (int) (1200 * e->burst_spread / spd);
  int any = 0;
  for (int i = 0; i < e->burst_count; i++)
    if (burst_active(&e->bursts[i])) { any = 1; break; }
  int delay = !any ? 200 : rnd_range(e, lo > 200 ? lo : 200, hi > 400 ? hi : 400);
  e->ambient_due_s = e->now_s + delay / 1000.0;
}

static void ambient_fire(PoxEngine *e)
{
  e->ambient_due_s = 0.0;
  if (!e->ambient) return;

  /* Fire the lead burst NOW into a FREE slot. This used to always write slot 0,
   * which clobbered whatever burst was still animating there. For fast bursts
   * that was invisible (slot 0 had already finished), but a slow/long setting
   * makes bursts outlive the gap between volleys (duration 0.8/speed s vs. a
   * volley gap of at most ~0.72/speed s), so the in-flight burst got cut off
   * abruptly and restarted with a short tail. Never overwrite an active slot; if
   * the whole fan is still busy, skip this volley — a handful of concurrent
   * bursts is the intended density anyway. */
  int lead = -1;
  for (int i = 0; i < e->burst_count; i++)
    if (!burst_active(&e->bursts[i])) { lead = i; break; }
  if (lead >= 0)
    burst_begin(e, lead, rnd01(e) * e->perim, burst_palette_color(e));

  /* Stagger the rest of the fan into the remaining free slots. `stagger` ramps
   * the delay independently of the physical slot index, so which free slots we
   * happen to land in no longer perturbs the timing. */
  int stagger = 1;
  for (int i = 0; i < e->burst_count; i++) {
    if (i == lead || burst_active(&e->bursts[i])) continue;
    int lo = (int) (150 * stagger * e->burst_spread);
    int hi = (int) (600 * stagger * e->burst_spread);
    e->bursts[i].due_s = e->now_s + rnd_range(e, lo > 50 ? lo : 50, hi > 100 ? hi : 100) / 1000.0;
    stagger++;
  }
  ambient_schedule(e);
}

static void advance(PoxEngine *e, PoxBurst *b)
{
  if (b->progress < 0.0) return;
  double raw = b->duration_s > 0.0
             ? (e->now_s - b->start_s) / b->duration_s : 1.0;
  if (raw < 0.0) raw = 0.0;
  if (raw >= 1.0) { b->progress = -1.0; b->start_s = 0.0; b->duration_s = 0.0; return; }
  b->raw = raw;
  double inv = 1.0 - raw;
  b->progress = 1.0 - inv * inv * inv;   /* ease-out cubic */
}

/* ---- public API ---- */
PoxEngine *pox_engine_new(void)
{
  PoxEngine *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  e->scale = 1;
  e->edge_mask = 0xF;          /* all four edges on (calloc would otherwise = draw nothing) */
  e->rng = 0x1234567u;
  e->burst_count = 4;
  e->burst_spread = 1.0;
  e->os_edge = -1;
  e->os_progress = -1.0;
  e->kind = POX_KIND_NONE;
  e->proc_progress = -1.0;
  e->now_s = 1.0;              /* never 0, so start/due times of 0 unambiguously mean "none" */
  e->gain = 1.0;               /* fully present unless a (re)start fades it in */
  for (int i = 0; i < POX_MAX_BURSTS; i++)
    e->bursts[i].progress = -1.0;
  e->pal_last = -1;                          /* no colour dealt yet */
  for (int i = 0; i < POX_PALETTE_MAX; i++)
    e->pal_perm[i] = (uint8_t) i;            /* identity permutation until first reshuffle */
  pox_tunables_default(&e->tune);
  return e;
}

void pox_engine_free(PoxEngine *e) { free(e); }

void pox_engine_set_surface(PoxEngine *e, int width, int height, int scale)
{
  e->width = width; e->height = height; e->scale = scale > 0 ? scale : 1;
  e->perim = 2.0 * (width + height);
}

void pox_engine_set_corner_radius(PoxEngine *e, int top, int bottom)
{
  e->corner_top    = top > 0 ? top : 0;
  e->corner_bottom = bottom > 0 ? bottom : 0;
}

void pox_engine_set_edge_mask(PoxEngine *e, int top, int right, int bottom, int left)
{
  e->edge_mask = (top    ? 0x1 : 0)
               | (right  ? 0x2 : 0)
               | (bottom ? 0x4 : 0)
               | (left   ? 0x8 : 0);
}

void pox_engine_set_seed(PoxEngine *e, unsigned seed)
{
  if (!e) return;
  /* Mix so structured seeds (a per-attach counter, a window id, a pointer)
   * disperse well, then take one draw as this engine's phase. Distinct seeds
   * give each engine its own RNG stream (ambient/fireworks timing + colours)
   * AND its own start lead-in (applied whenever the animation is armed), so
   * independent objects — panel vs. active window vs. a per-app window — animate
   * on their own clock instead of marching in lockstep. */
  uint32_t s = seed * 2654435761u + 0x9e3779b9u;
  s ^= s >> 15;
  e->rng = s ? s : 0x1234567u;
  e->seed_phase = rnd01(e);
}

void pox_engine_set_tunables(PoxEngine *e, const PoxTunables *t) { e->tune = *t; }

void pox_engine_set_ambient(PoxEngine *e, int enabled)
{
  e->want_ambient = !!enabled;
  if (e->ambient == !!enabled) return;
  e->ambient = !!enabled;
  if (!e->ambient)
    e->ambient_due_s = 0.0;   /* a stale due time would keep pox_engine_active() true */
  else if (e->ambient_due_s == 0.0)
    /* Stagger the first auto-burst by this engine's phase so independent
     * ambient/fireworks engines don't all fire on the same frame (the per-engine
     * RNG stream then keeps them drifting). seed_phase is 0 by default. */
    e->ambient_due_s = e->now_s + 0.05 + e->seed_phase * 0.6;
}

void pox_engine_set_palette_colors(PoxEngine *e, const PoxColor *cols, int n)
{
  if (!e) return;
  if (!cols || n <= 0) { e->palette_n = 0; e->pal_bag_n = 0; e->pal_last = -1; return; }
  if (n > POX_PALETTE_MAX) n = POX_PALETTE_MAX;
  for (int i = 0; i < n; i++) e->palette[i] = cols[i];
  e->palette_n = n;
  /* New palette size: rebuild the bag on next deal and reset the permutation to
   * identity (kept in range; reshuffled at the next geometric cycle). */
  e->pal_bag_n = 0; e->pal_bag_pos = 0; e->pal_last = -1;
  for (int i = 0; i < POX_PALETTE_MAX; i++) e->pal_perm[i] = (uint8_t) i;
}

void pox_engine_set_palette(PoxEngine *e, int id)
{
  PoxColor tmp[POX_PALETTE_MAX];
  int n = pox_palette_colors(id, tmp, POX_PALETTE_MAX);
  if (n > 0) pox_engine_set_palette_colors(e, tmp, n);
}

/* Per-kind loop duration, ms (matches kgx_edge_set_process_particle). */
static double proc_duration_ms(int kind, double spd)
{
  if (spd <= 0.0) spd = 1.0;
  switch (kind) {
  case POX_KIND_ROTATE:    return 3500.0 / spd;
  case POX_KIND_PING_PONG: return 1200.0 / spd;
  case POX_KIND_CORNERS:
  case POX_KIND_PULSE_OUT: return 2500.0 / spd;
  case POX_KIND_LASER:     return 1400.0 / spd;   /* fast fire cadence */
  case POX_KIND_TRACER:    return 5000.0 / spd;   /* one slow lap */
  case POX_KIND_COMET:     return 6000.0 / spd;   /* slower, dramatic lap */
  case POX_KIND_SPINNER:   return 2600.0 / spd;
  case POX_KIND_RIPPLE:    return 2000.0 / spd;
  case POX_KIND_CHARGE:    return 2400.0 / spd;
  case POX_KIND_SPREAD:    return 1500.0 / spd;   /* fast volley cadence */
  case POX_KIND_RADAR:     return 4000.0 / spd;
  case POX_KIND_COUNTERSPIN: return 5000.0 / spd;
  case POX_KIND_SNAKE:     return 5000.0 / spd;
  case POX_KIND_BREATHE:   return 3600.0 / spd;   /* slow breath */
  case POX_KIND_STROBE:    return 2000.0 / spd;
  case POX_KIND_FIREFLIES: return 4000.0 / spd;
  default:                 return 3000.0 / spd;
  }
}

/* (Re)start the configured kind from the very beginning. Nothing of this engine
 * is in flight afterwards; the first pass (or auto-volley) begins after a short
 * per-engine lead-in, at the TOP of the pass — never part-way through — and the
 * master gain fades up from zero as it does. The lead-in also de-syncs engines
 * armed in the same frame (it scales with seed_phase), replacing the old trick of
 * back-dating the loop, which made a fresh ring appear mid-animation. */
static void engine_arm(PoxEngine *e)
{
  double lead = POX_LEAD_MIN_S + e->seed_phase * POX_LEAD_SPREAD_S;

  e->finishing = 0;
  e->fin_fade  = 0;
  e->fin_end_s = 0.0;
  for (int i = 0; i < POX_MAX_BURSTS; i++) {
    PoxBurst *b = &e->bursts[i];
    b->progress = -1.0; b->start_s = 0.0; b->due_s = 0.0; b->duration_s = 0.0;
  }
  e->os_edge = -1; e->os_progress = -1.0; e->os_start_s = 0.0;
  e->proc_cycle = 0;
  e->reverse = (e->reverse_mode == 1) ? 1 : 0;

  if (kind_is_geometric(e->kind)) {
    preset_reshuffle(e);   /* shuffle the first pass; tick reshuffles once each pass completes */
    e->proc_start_s  = e->now_s + lead;
    e->proc_progress = 0.0;
    e->gain          = 0.0;
    e->gain_hold_s   = e->proc_start_s;
  } else {
    /* Bursts carry their own attack/release + life guard: no master fade needed. */
    e->gain        = 1.0;
    e->gain_hold_s = 0.0;
    e->ambient       = e->want_ambient;
    e->ambient_due_s = e->ambient ? e->now_s + lead : 0.0;
  }
}

void pox_engine_set_kind(PoxEngine *e, PoxKind kind, int reverse, PoxColor color)
{
  if (!e) return;

  e->kind         = kind;
  /* reverse is tri-state: 0 forward, 1 reverse, 2 loop (alternate direction on
   * every geometric cycle, flipped at the re-arm in tick()). Loop starts
   * forward. */
  e->reverse_mode = reverse;
  /* a < 0 sentinel => no per-app color set; use a cool default tone. */
  e->proc_color = (color.a >= 0.0f) ? color
                                    : (PoxColor){ 0.55f, 0.78f, 1.0f, 1.0f };

  if (kind_is_geometric(kind)) {
    /* Snapshot the tunables (already set by the caller); tick() re-arms the
     * timeline on completion so the motion is continuous. */
    e->ambient = e->want_ambient = 0;
    e->ambient_due_s   = 0.0;
    e->proc_tune       = e->tune;
    e->proc_duration_s = proc_duration_ms(kind, e->tune.speed) / 1000.0;
    /* Constant-speed motions run linear; the rest ease-out for a nicer pulse. */
    e->proc_linear     = (kind == POX_KIND_ROTATE  || kind == POX_KIND_PING_PONG ||
                          kind == POX_KIND_LASER   || kind == POX_KIND_TRACER    ||
                          kind == POX_KIND_COMET   || kind == POX_KIND_SPINNER   ||
                          kind == POX_KIND_SPREAD  || kind == POX_KIND_RADAR     ||
                          kind == POX_KIND_COUNTERSPIN || kind == POX_KIND_SNAKE ||
                          kind == POX_KIND_BREATHE || kind == POX_KIND_STROBE    ||
                          kind == POX_KIND_FIREFLIES);
  } else {
    e->proc_progress   = -1.0;
    e->proc_start_s    = 0.0;
    e->proc_duration_s = 0.0;
    /* AMBIENT/FIREWORKS drive the auto-burst fan; SCROLL loops an overscroll
     * beam from tick(); NONE is quiet. Give fireworks a denser, tighter fan. */
    e->burst_count  = (kind == POX_KIND_FIREWORKS) ? 6 : 4;
    e->burst_spread = (kind == POX_KIND_FIREWORKS) ? 0.6 : 1.0;
    e->want_ambient = (kind == POX_KIND_AMBIENT || kind == POX_KIND_FIREWORKS) ? 1 : 0;
  }
  engine_arm(e);
}

void pox_engine_start(PoxEngine *e)
{
  if (e) engine_arm(e);
}

void pox_engine_finish(PoxEngine *e, double max_s)
{
  if (!e) return;
  double end  = e->now_s;   /* nothing in flight => idle right away */
  int    fade = 0;          /* does something need the master gain glide? */

  /* Start nothing new: no more auto-volleys, no volley slots still waiting. */
  e->ambient = 0;
  e->ambient_due_s = 0.0;
  for (int i = 0; i < POX_MAX_BURSTS; i++) {
    PoxBurst *b = &e->bursts[i];
    if (b->progress < 0.0) { b->due_s = 0.0; continue; }
    double b_end = b->start_s + b->duration_s;   /* in flight: its life guard fades it out */
    if (b_end > end) end = b_end;
  }

  if (e->proc_progress >= 0.0) {
    if (e->now_s < e->proc_start_s) {
      e->proc_progress = -1.0;               /* still in its lead-in: nothing on screen */
    } else if (kind_has_pass_end(e->kind)) {
      double p_end = e->proc_start_s + e->proc_duration_s;   /* play this pass out */
      if (p_end > end) end = p_end;
      if (!pass_end_self_fades(e)) fade = 1;
    } else {
      double c_end = e->now_s + POX_FADE_CONT_S;             /* keep moving, fade away */
      if (c_end > end) end = c_end;
      fade = 1;
    }
  }

  if (e->os_edge >= 0 && e->os_progress >= 0.0) {
    double o_end = e->os_start_s > 0.0 ? e->os_start_s + e->os_duration_s
                                       : e->now_s + POX_FADE_OUT_S;   /* host-driven beam */
    if (o_end > end) end = o_end;
    if (e->os_start_s <= 0.0 || e->tune.env_release <= 0.01f) fade = 1;
  }

  if (max_s > 0.0 && e->now_s + max_s < end) { end = e->now_s + max_s; fade = 1; }
  if (e->finishing) {                          /* never prolong a wind-down already running */
    if (e->fin_end_s < end) end = e->fin_end_s;
    else if (e->fin_end_s > end) fade = 1;   /* shortened: it can no longer end on its own */
    fade |= e->fin_fade;
  }
  e->finishing = 1;
  e->fin_fade  = fade;
  e->fin_end_s = end;
}

void pox_engine_resume(PoxEngine *e)
{
  if (!e || !e->finishing) return;
  if (e->now_s >= e->fin_end_s) { engine_arm(e); return; }   /* already gone: start fresh */

  e->finishing   = 0;
  e->fin_fade    = 0;
  e->fin_end_s   = 0.0;
  e->gain_hold_s = 0.0;   /* climb straight back up from wherever the gain glided to */

  if (kind_is_geometric(e->kind)) {
    if (e->proc_progress < 0.0)   /* its last pass already ended: begin a new one cleanly */
      engine_arm(e);
  } else if (e->want_ambient) {
    e->ambient = 1;
    ambient_schedule(e);
  }
}

void pox_engine_burst(PoxEngine *e, float pos, PoxColor color)
{
  if (e->perim <= 0.0) return;
  for (int i = e->burst_count; i < POX_MAX_BURSTS; i++) {   /* manual slots */
    if (!burst_active(&e->bursts[i])) {
      double head = fmod((double) pos, 1.0);
      if (head < 0.0) head += 1.0;
      burst_begin(e, i, head * e->perim, color);
      return;
    }
  }
}

void pox_engine_overscroll(PoxEngine *e, PoxEdge edge, float progress, PoxColor color)
{
  e->os_edge = (progress < 0.0f) ? -1 : (int) edge;
  e->os_progress = (progress < 0.0f) ? -1.0 : progress;
  e->os_color = color;
  e->os_start_s = 0.0;   /* host-driven, no internal timeline */
}

void pox_engine_fire_overscroll(PoxEngine *e, PoxEdge edge, PoxColor color)
{
  if (!e) return;
  e->os_edge = (int) edge;
  e->os_color = color;
  e->os_progress = 0.0;
  e->os_start_s = e->now_s;
  e->os_duration_s = 0.6;   /* matches BASE_OVERSCROLL_MS */
}

static void emit_overscroll(PoxEngine *e, PoxInstance *out, size_t *count, size_t cap)
{
  const PoxTunables *tt = &e->tune;
  double w = e->width, h = e->height, perim = e->perim, prog = e->os_progress;
  float env = pox_envelope(prog, tt->env_attack, tt->env_release, tt->env_curve);
  float a = env * 0.9f;
  double corner, h_head, v_head;
  int h_trail, v_trail;

  /* Corner burst along two adjacent edges (style 0 of the original). */
  if (e->os_edge == POX_EDGE_BOTTOM) {
    corner = w + h;
    h_head = fmod(corner + w * prog, perim);
    v_head = fmod(corner - h * prog + perim, perim);
    h_trail = -1; v_trail = +1;
  } else {
    corner = w;
    h_head = fmod(corner - w * prog + perim, perim);
    v_head = fmod(corner + h * prog, perim);
    h_trail = +1; v_trail = -1;
  }
  emit_segment(e, out, count, cap, h_head, POX_BASE_SEG, a, e->os_color, h_trail, tt, prog);
  emit_segment(e, out, count, cap, v_head, POX_BASE_SEG, a, e->os_color, v_trail, tt, prog);
}

/* Stable pseudo-random in [0,1) from an integer key (sin hash) — used where a
 * choice must be fixed for a whole loop cycle (e.g. laser's per-volley spot). */
static double pox_hash01(unsigned n)
{
  double s = sin((double) n * 12.9898 + 78.233) * 43758.5453;
  return s - floor(s);
}

/* Emit a uniform-alpha ring of blocks around the whole perimeter. Each block is
 * a 1-block segment, which sidesteps emit_segment's per-segment trailing fade —
 * that's what makes the ring uniform (used by breathe / strobe / the radar
 * backdrop). Block spacing scales with thickness so the ring stays continuous. */
static void emit_ring(PoxEngine *e, PoxInstance *out, size_t *count, size_t cap,
                      float alpha, PoxColor color, const PoxTunables *tune)
{
  if (alpha <= 0.003f) return;
  double spacing = (double) tune->thickness * (tune->gap ? 1.0 : 1.6);
  if (spacing < 4.0) spacing = 4.0;
  int n = (int) (e->perim / spacing);
  if (n < 4)   n = 4;
  if (n > 400) n = 400;
  double step = e->perim / n;
  for (int k = 0; k < n; k++) {
    if (*count >= cap) break;
    emit_segment(e, out, count, cap, k * step, 1.0, alpha, color, +1, tune, 1.0);
  }
}

/* ---- geometric kinds (ported verbatim from kgx-edge.c's per-preset switch,
 * with kgx_edge_draw_segment -> emit_segment and the four-widget side cull
 * dropped). Driven by the looping proc_* timeline. ---- */
static void emit_kind(PoxEngine *e, PoxInstance *out, size_t *count, size_t cap)
{
  if (e->proc_progress < 0.0) return;

  const PoxTunables *pt = &e->proc_tune;
  double w = e->width, h = e->height, perim = e->perim;
  double p = e->proc_progress;
  float  env = pox_envelope(p, pt->env_attack, pt->env_release, pt->env_curve);
  float  a = env * 0.8f;
  double seg_full = POX_BASE_SEG * pt->tail_length * 2.0;
  double tail_env, seg;
  /* Geometric presets honour the active palette: multi-arm kinds (corners,
   * pulse-out) colour each arm by its segment index; single-arm kinds (rotate,
   * ping-pong) step one palette colour per loop cycle. "Solid" is a 1-colour
   * palette, so this transparently collapses back to the per-app proc_color. */
  PoxColor col_cycle = preset_palette_color(e, e->proc_cycle, e->proc_color);
  /* First pass after a (re)start: the lapping trails (tracer, comet, radar wedge,
   * counter-spin, snake) grow out of their start point instead of appearing at
   * full length — later passes are seamless continuations of the lap. */
  double grown = (e->proc_cycle == 0) ? perim * p : HUGE_VAL;

  /* Tail envelope: rotate keeps a full tail (always in motion); retract pulls
   * the tail back faster than alpha fades; everything else grows on attack. */
  if (e->kind == POX_KIND_ROTATE) {
    tail_env = 1.0;
  } else if (pt->release_mode == POX_RELEASE_RETRACT) {
    float raw = pox_envelope(p, pt->env_attack, pt->env_release, 1);
    tail_env = (double) (raw * raw);
  } else {
    tail_env = pox_envelope(p, pt->env_attack, 0.0, pt->env_curve);
  }
  seg = seg_full * tail_env;

  switch (e->kind) {
  case POX_KIND_CORNERS: {
    double corner_a, corner_b, travel, clamped_seg, a_cw, a_ccw, b_cw, b_ccw;
    if (e->reverse) { corner_a = w;   corner_b = 2.0 * w + h; }
    else            { corner_a = 0.0; corner_b = w + h;       }
    travel = (w + h) / 2.0 * p;
    clamped_seg = seg < travel ? seg : travel;
    a_cw  = fmod(corner_a + travel, perim);
    a_ccw = fmod(corner_a - travel + perim * 2.0, perim);
    b_cw  = fmod(corner_b + travel, perim);
    b_ccw = fmod(corner_b - travel + perim * 2.0, perim);
    emit_segment(e, out, count, cap, a_cw,  clamped_seg, a, preset_palette_color(e, 0, e->proc_color), -1, pt, p);
    emit_segment(e, out, count, cap, a_ccw, clamped_seg, a, preset_palette_color(e, 1, e->proc_color), +1, pt, p);
    emit_segment(e, out, count, cap, b_cw,  clamped_seg, a, preset_palette_color(e, 2, e->proc_color), -1, pt, p);
    emit_segment(e, out, count, cap, b_ccw, clamped_seg, a, preset_palette_color(e, 3, e->proc_color), +1, pt, p);
    break;
  }
  case POX_KIND_PULSE_OUT: {
    double center, spread, clamped_seg, left_head, right_head;
    center = e->reverse ? (w + h + w / 2.0) : (w / 2.0);
    spread = (perim / 4.0) * p;
    clamped_seg = seg < spread ? seg : spread;
    left_head  = fmod(center - spread + perim, perim);
    right_head = fmod(center + spread, perim);
    emit_segment(e, out, count, cap, left_head,  clamped_seg, a, preset_palette_color(e, 0, e->proc_color), +1, pt, p);
    emit_segment(e, out, count, cap, right_head, clamped_seg, a, preset_palette_color(e, 1, e->proc_color), -1, pt, p);
    break;
  }
  case POX_KIND_ROTATE: {
    int    dir   = e->reverse ? -1 : +1;
    int    trail = e->reverse ? +1 : -1;
    double half_p = fmod(p * 2.0, 1.0);
    double eased  = 1.0 - (1.0 - half_p) * (1.0 - half_p) * (1.0 - half_p);
    float  lap_env = pox_envelope(half_p, pt->env_attack, pt->env_release, pt->env_curve);
    float  lap_a   = lap_env * 0.8f;
    double lap_tail, lap_seg, travel, clamped_seg, offset, head;
    if (pt->release_mode == POX_RELEASE_RETRACT) {
      float raw = pox_envelope(half_p, pt->env_attack, pt->env_release, 1);
      lap_tail = (double) (raw * raw);
    } else {
      lap_tail = pox_envelope(half_p, pt->env_attack, 0.0, pt->env_curve);
    }
    lap_seg = seg_full * lap_tail;
    travel  = (perim / 2.0) * eased;
    clamped_seg = (lap_seg * 2.0) < travel ? (lap_seg * 2.0) : travel;
    offset = (p >= 0.5) ? perim / 2.0 : 0.0;
    head   = fmod(dir * travel + offset + perim, perim);
    emit_segment(e, out, count, cap, head, clamped_seg, lap_a, col_cycle, trail, pt, half_p);
    break;
  }
  case POX_KIND_PING_PONG: {
    double edge_start, half_p = fmod(p * 2.0, 1.0);
    int    returning = (p >= 0.5);
    float  pp_env = pox_envelope(half_p, pt->env_attack, pt->env_release, pt->env_curve);
    float  pp_a   = pp_env * 0.9f;
    double pp_tail, pp_seg, travel, clamped_seg, pos;
    int    trail;
    edge_start = e->reverse ? (w + h) : 0.0;
    if (pt->release_mode == POX_RELEASE_RETRACT) {
      float raw = pox_envelope(half_p, pt->env_attack, pt->env_release, 1);
      pp_tail = (double) (raw * raw);
    } else {
      pp_tail = pox_envelope(half_p, pt->env_attack, 0.0, pt->env_curve);
    }
    pp_seg = POX_BASE_SEG * pp_tail;
    travel = w * half_p;
    clamped_seg = pp_seg < travel ? pp_seg : travel;
    if (!returning) {
      pos   = fmod(edge_start + travel + perim, perim);
      trail = -1;
    } else {
      pos   = fmod(edge_start + w * (1.0 - half_p) + perim, perim);
      trail = +1;
    }
    emit_segment(e, out, count, cap, pos, clamped_seg, pp_a, col_cycle, trail, pt, half_p);
    break;
  }
  case POX_KIND_LASER: {
    /* A shooter: each loop cycle picks a fresh random spot + direction (stable
     * for the whole cycle), then fires a short burst of bolts — pew pew pew —
     * that shoot out HEAD-first and stay bright until they pop at the end. The
     * next cycle relocates and fires again, so it reads as discrete volleys
     * rather than a continuous streak. */
    double origin = pox_hash01((unsigned) e->proc_cycle * 2u) * perim;
    int    dir    = pox_hash01((unsigned) e->proc_cycle * 2u + 1u) < 0.5 ? +1 : -1;
    double range  = (w < h ? w : h) * 0.9;     /* travel ~one edge */
    const int N   = 3;
    double bolt   = seg_full * 0.22;
    for (int k = 0; k < N; k++) {
      double tk = (double) k * 0.16;           /* staggered fire times */
      double lk = (p - tk) / 0.42;             /* this bolt's own 0..1 flight */
      if (lk < 0.0 || lk > 1.0) continue;      /* not fired yet / already gone */
      double d  = fmod(origin + dir * range * lk + 2.0 * perim, perim);
      float  al = (lk < 0.8) ? 0.95f : 0.95f * (float) ((1.0 - lk) / 0.2);  /* bright, pop at end */
      emit_segment(e, out, count, cap, d, bolt, al,
                   preset_palette_color(e, k, e->proc_color), -dir, pt, lk);
    }
    break;
  }
  case POX_KIND_TRACER: {
    /* Evenly-spaced bolts chasing each other around the whole perimeter. */
    int    dir  = e->reverse ? -1 : +1;
    const int N = 5;
    double bolt = seg_full * 0.45;
    if (bolt > grown) bolt = grown;
    for (int k = 0; k < N; k++) {
      double head = fmod(dir * perim * p + (double) k * (perim / N) + 2.0 * perim, perim);
      emit_segment(e, out, count, cap, head, bolt, 0.85f,
                   preset_palette_color(e, k, e->proc_color), -dir, pt, p);
    }
    break;
  }
  case POX_KIND_COMET: {
    /* One long glowing tail lapping the perimeter; colour steps each lap. */
    int    dir  = e->reverse ? -1 : +1;
    double head = fmod(dir * perim * p + 2.0 * perim, perim);
    double tail = seg_full * 2.5;
    if (tail > grown) tail = grown;
    emit_segment(e, out, count, cap, head, tail, 0.85f, col_cycle, -dir, pt, p);
    break;
  }
  case POX_KIND_SPINNER: {
    /* A loader arc that grows from a point (tail anchored, head advances), then
     * retracts to a point at the far end (head anchored, tail catches up) — and
     * the next cycle resumes from exactly that far point, so it finishes cleanly
     * and restarts in place instead of jumping. Walks ~one arc per cycle. */
    int    dir    = e->reverse ? -1 : +1;
    double maxarc = seg_full * 1.6;
    double base   = dir * (double) e->proc_cycle * maxarc;
    double head, tail;
    if (p < 0.5) {                       /* grow: tail anchored, head advances */
      double q = p * 2.0, eq = 1.0 - (1.0 - q) * (1.0 - q) * (1.0 - q);
      tail = base;
      head = base + dir * maxarc * eq;
    } else {                             /* shrink: head anchored, tail catches up */
      double q = (p - 0.5) * 2.0, eq = 1.0 - (1.0 - q) * (1.0 - q) * (1.0 - q);
      head = base + dir * maxarc;
      tail = base + dir * maxarc * eq;
    }
    double arc = fabs(head - tail);
    if (arc < 1.0) arc = 1.0;
    double hd = fmod(head, perim);
    if (hd < 0.0) hd += perim;
    emit_segment(e, out, count, cap, hd, arc, 0.85f, col_cycle, -dir, pt, p);
    break;
  }
  case POX_KIND_RIPPLE: {
    /* A pulse leaves one corner, races both ways around, and collides at the
     * antipode (half the perimeter each way). */
    double origin  = e->reverse ? (w + h) : 0.0;
    double spread  = (perim / 2.0) * p;
    double pulse   = seg_full * 0.6;
    double clamped = pulse < spread ? pulse : spread;
    if (clamped < 1.0) clamped = 1.0;
    double lh = fmod(origin - spread + 2.0 * perim, perim);
    double rh = fmod(origin + spread, perim);
    emit_segment(e, out, count, cap, lh, clamped, a, preset_palette_color(e, 0, e->proc_color), +1, pt, p);
    emit_segment(e, out, count, cap, rh, clamped, a, preset_palette_color(e, 1, e->proc_color), -1, pt, p);
    break;
  }
  case POX_KIND_CHARGE: {
    /* First half: two arms implode from spread to a point (charging, brightening);
     * second half: they fire back outward, fading. A repeating charge-shot. */
    double origin = w / 2.0;
    int    fire   = (p >= 0.5);
    double hp     = fire ? (p - 0.5) * 2.0 : p * 2.0;
    double spread = (perim / 3.0) * (fire ? hp : (1.0 - hp));
    float  al     = fire ? (0.9f * (1.0f - (float) hp)) : (0.5f + 0.4f * (float) hp);
    int    lt     = fire ? +1 : -1;
    int    rt     = fire ? -1 : +1;
    double pulse  = seg_full * 0.5;
    double clamped = pulse < spread ? pulse : spread;
    if (clamped < 1.0) clamped = 1.0;
    double lh = fmod(origin - spread + 2.0 * perim, perim);
    double rh = fmod(origin + spread, perim);
    emit_segment(e, out, count, cap, lh, clamped, al, preset_palette_color(e, 0, e->proc_color), lt, pt, hp);
    emit_segment(e, out, count, cap, rh, clamped, al, preset_palette_color(e, 1, e->proc_color), rt, pt, hp);
    break;
  }
  case POX_KIND_SPREAD: {
    /* A repeating shotgun volley: N bolt-pairs leave one fixed point together and
     * fan out both ways at staggered speeds, staying bright so the point of
     * origin reads clearly, then popping at the end before the next volley. */
    double origin = w / 2.0;
    const int N = 4;
    double bolt = seg_full * 0.28;
    float  al   = (p < 0.85) ? 0.9f : 0.9f * (float) ((1.0 - p) / 0.15);
    for (int k = 0; k < N; k++) {
      double sk = 0.45 + 0.55 * (double) k / (N - 1);   /* staggered speeds */
      double spread = (perim / 2.8) * sk * p;
      double lh = fmod(origin - spread + 2.0 * perim, perim);
      double rh = fmod(origin + spread, perim);
      emit_segment(e, out, count, cap, lh, bolt, al, preset_palette_color(e, k, e->proc_color), +1, pt, p);
      emit_segment(e, out, count, cap, rh, bolt, al, preset_palette_color(e, k, e->proc_color), -1, pt, p);
    }
    break;
  }
  case POX_KIND_RADAR: {
    /* A bright wedge sweeps around over a dim full ring; the wedge's own
     * trailing fade is the radar afterglow. */
    int dir = e->reverse ? -1 : +1;
    emit_ring(e, out, count, cap, 0.15f, col_cycle, pt);
    double head = fmod(dir * perim * p + 2.0 * perim, perim);
    double wedge = seg_full * 3.0;
    if (wedge > grown) wedge = grown;
    emit_segment(e, out, count, cap, head, wedge, 0.9f, col_cycle, -dir, pt, p);
    break;
  }
  case POX_KIND_COUNTERSPIN: {
    /* Two trails lapping in opposite directions, crossing twice per lap. */
    double tail = seg_full * 1.2;
    if (tail > grown) tail = grown;
    double h1 = fmod(+perim * p + 2.0 * perim, perim);
    double h2 = fmod(-perim * p + 2.0 * perim, perim);
    emit_segment(e, out, count, cap, h1, tail, 0.85f, preset_palette_color(e, 0, e->proc_color), -1, pt, p);
    emit_segment(e, out, count, cap, h2, tail, 0.85f, preset_palette_color(e, 1, e->proc_color), +1, pt, p);
    break;
  }
  case POX_KIND_SNAKE: {
    /* A contiguous solid body crawling the perimeter (seed it gapless). */
    int dir = e->reverse ? -1 : +1;
    double head = fmod(dir * perim * p + 2.0 * perim, perim);
    double body = seg_full * 1.6;
    if (body > grown) body = grown;
    emit_segment(e, out, count, cap, head, body, 0.9f, col_cycle, -dir, pt, p);
    break;
  }
  case POX_KIND_BREATHE: {
    /* The whole outline glows up and down in unison; colour steps each breath. */
    float br = 0.22f + 0.65f * (float) (0.5 - 0.5 * cos(2.0 * 3.141592653589793 * p));
    emit_ring(e, out, count, cap, br, col_cycle, pt);
    break;
  }
  case POX_KIND_STROBE: {
    /* The whole outline blinks on/off, four beats per cycle. */
    double ph = fmod(p * 4.0, 1.0);
    emit_ring(e, out, count, cap, ph < 0.45 ? 0.9f : 0.0f, col_cycle, pt);
    break;
  }
  case POX_KIND_FIREFLIES: {
    /* Sparse blocks at fixed pseudo-random spots, each glimmering on its own
     * hash-derived phase (stable frame-to-frame, so they twinkle in place). */
    const int M = 14;
    for (int k = 0; k < M; k++) {
      double hpos = sin((double) (k + 1) * 12.9898) * 43758.5453;
      double hph  = sin((double) (k + 1) * 78.2330) * 12345.6789;
      hpos -= floor(hpos); hph -= floor(hph);
      double tloc = fmod(p + hph, 1.0);
      float  gl = (float) (0.5 - 0.5 * cos(2.0 * 3.141592653589793 * tloc));
      gl *= gl;
      if (gl > 0.02f)
        emit_segment(e, out, count, cap, hpos * perim, 1.0, gl * 0.9f,
                     preset_palette_color(e, k, e->proc_color), +1, pt, 1.0);
    }
    break;
  }
  default:
    break;
  }
}

/* Advance the master gain one frame: hold through the lead-in, fade up after it,
 * and during a wind-down that needs it glide linearly to land on 0 exactly at
 * fin_end_s (from wherever it is, so a re-target mid-fade stays continuous). */
static void gain_advance(PoxEngine *e, double dt)
{
  if (e->finishing) {
    double left = e->fin_end_s - e->now_s;
    if (left <= 0.0) { e->gain = 0.0; return; }
    if (e->fin_fade && left < POX_FADE_OUT_S) { e->gain *= left / (left + dt); return; }
  }
  if (e->gain < 1.0 && e->now_s >= e->gain_hold_s) {
    e->gain += dt / POX_FADE_IN_S;
    if (e->gain > 1.0) e->gain = 1.0;
  }
}

/* A wind-down that has run its course: drop whatever is left (already faded to
 * nothing) so the engine goes idle. finishing stays set until the next start. */
static void engine_stop(PoxEngine *e)
{
  for (int i = 0; i < POX_MAX_BURSTS; i++) {
    PoxBurst *b = &e->bursts[i];
    b->progress = -1.0; b->start_s = 0.0; b->due_s = 0.0; b->duration_s = 0.0;
  }
  e->ambient = 0; e->ambient_due_s = 0.0;
  e->proc_progress = -1.0;
  e->os_edge = -1; e->os_progress = -1.0; e->os_start_s = 0.0;
  e->gain = 0.0;
}

size_t pox_engine_tick(PoxEngine *e, double dt, PoxInstance *out, size_t cap)
{
  size_t count = 0;
  if (!e || e->perim <= 0.0 || !out || cap == 0) return 0;

  /* A frame gap longer than POX_MAX_DT_S means the host was idle (compositor
   * asleep, window hidden) — advancing by all of it would leap every animation
   * part-way through. Treat it as one ordinary frame instead. */
  if (!(dt > 0.0)) dt = 0.0;   /* also rejects NaN */
  if (dt > POX_MAX_DT_S) dt = POX_MAX_DT_S;
  e->now_s += dt;

  if (e->finishing && e->now_s >= e->fin_end_s) {
    engine_stop(e);
    return 0;
  }
  gain_advance(e, dt);

  /* fire scheduled ambient work */
  if (e->ambient) {
    if (e->ambient_due_s > 0.0 && e->now_s >= e->ambient_due_s)
      ambient_fire(e);
    for (int i = 0; i < e->burst_count; i++)
      if (e->bursts[i].due_s > 0.0 && e->now_s >= e->bursts[i].due_s)
        burst_begin(e, i, rnd01(e) * e->perim, burst_palette_color(e));
    if (e->ambient_due_s == 0.0)
      ambient_schedule(e);
  }

  /* advance + emit all active bursts */
  for (int i = 0; i < POX_MAX_BURSTS; i++) {
    advance(e, &e->bursts[i]);
    if (e->bursts[i].progress >= 0.0)
      emit_burst(e, &e->bursts[i], out, &count, cap);
  }

  /* geometric-kind timeline: advance, then loop for a continuous per-window look.
   * proc_progress >= 0 is the "armed" flag; nothing runs (or is drawn) until the
   * lead-in has elapsed, so every pass starts from its top. */
  if (e->proc_progress >= 0.0 && e->proc_duration_s > 0.0 && e->now_s >= e->proc_start_s) {
    double raw = (e->now_s - e->proc_start_s) / e->proc_duration_s;
    if (raw >= 1.0 && e->finishing && kind_has_pass_end(e->kind)) {
      e->proc_progress = -1.0;                 /* winding down: that was the last pass */
    } else if (raw >= 1.0) {                   /* re-arm: loop the animation */
      e->proc_start_s  = e->now_s;
      e->proc_progress = 0.0;
      e->proc_cycle++;                         /* step the palette colour each cycle */
      if (e->palette_n > 1 && e->proc_cycle % e->palette_n == 0)
        preset_reshuffle(e);                   /* reshuffle once a full pass is used (no repeats) */
      if (e->reverse_mode == 2)                /* loop: alternate direction */
        e->reverse = !e->reverse;
    } else {
      e->proc_progress = e->proc_linear
                       ? raw
                       : 1.0 - (1.0 - raw) * (1.0 - raw) * (1.0 - raw);
    }
  }
  if (e->now_s >= e->proc_start_s)
    emit_kind(e, out, &count, cap);

  /* scroll kind: keep re-firing an overscroll beam so it reads as a loop, each
   * fire stepping the palette (host-driven overscroll keeps its own colour). */
  if (e->kind == POX_KIND_SCROLL && e->os_edge < 0 && !e->finishing)
    pox_engine_fire_overscroll(e, POX_EDGE_TOP,
                               preset_palette_color(e, e->proc_cycle++, e->proc_color));

  /* self-animating overscroll timeline */
  if (e->os_start_s > 0.0 && e->os_edge >= 0) {
    double raw = e->os_duration_s > 0.0
               ? (e->now_s - e->os_start_s) / e->os_duration_s : 1.0;
    if (raw < 0.0) raw = 0.0;
    if (raw >= 1.0) {
      e->os_edge = -1; e->os_progress = -1.0; e->os_start_s = 0.0;
    } else {
      double inv = 1.0 - raw;
      e->os_progress = 1.0 - inv * inv * inv;
    }
  }

  if (e->os_edge >= 0 && e->os_progress >= 0.0)
    emit_overscroll(e, out, &count, cap);

  /* Master gain (the fade-in of a fresh start / the glide-out of a wind-down),
   * then clamp alpha to [0,1] and drop what can't be seen. A deep pulse_depth
   * drives a segment's pulse below zero (ambient and fireworks do). An 8-bit
   * target clamps that away, but a float (fp16 / HDR) target does not, and the
   * premultiplied blend then SUBTRACTS light: dark fringes along the ring. The
   * NaN-safe compare maps NaN to 0. Dropping the zeros also keeps them out of
   * the host's draw and damage. */
  const float g = e->gain < 1.0 ? (float) smooth01(e->gain) : 1.0f;
  size_t kept = 0;
  for (size_t i = 0; i < count; i++) {
    float a = out[i].color.a * g;
    if (!(a > 0.0f))
      continue;
    if (a > 1.0f) a = 1.0f;
    out[kept] = out[i];
    out[kept].color.a = a;
    kept++;
  }
  return kept;
}

int pox_engine_active(const PoxEngine *e)
{
  if (!e) return 0;
  if (e->finishing && e->now_s >= e->fin_end_s) return 0;   /* wound down */
  if (e->ambient || e->ambient_due_s > 0.0) return 1;
  if (e->proc_progress >= 0.0) return 1;            /* geometric kind looping (or in its lead-in) */
  if (e->kind == POX_KIND_SCROLL && !e->finishing) return 1;   /* scroll keeps re-firing */
  if (e->os_edge >= 0 && e->os_progress >= 0.0) return 1;
  for (int i = 0; i < POX_MAX_BURSTS; i++)
    if (burst_active(&e->bursts[i])) return 1;
  return 0;
}
