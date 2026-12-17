/* poxicle.h — toolkit/DE/OS-agnostic particle edge engine (simulation core).
 *
 * Zero dependencies: no GL, no Wayland, no toolkit. The simulation advances and
 * emits a flat array of PoxInstance; a renderer backend (poxicle-gl) draws them,
 * and a windowing backend (poxicle-wl / bring-your-own-context) hosts them. This
 * header is the seam that keeps the engine reusable everywhere.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- value types (plain data, no toolkit/GL coupling) ---- */

/* Straight (non-premultiplied) RGBA, components 0..1. `a` carries the per-particle
 * alpha (tail fade, envelope). The renderer premultiplies. */
typedef struct { float r, g, b, a; } PoxColor;

typedef enum {
  POX_SHAPE_SQUARE = 0,
  POX_SHAPE_CIRCLE,
  POX_SHAPE_DIAMOND,
  POX_SHAPE_TRIANGLE,
} PoxShape;

/* One particle to draw. Produced by the sim, consumed by a renderer.
 * Coordinates are surface pixels; (x,y) is the top-left of a size×size box. */
typedef struct {
  float    x, y;
  float    size;
  float    angle;   /* degrees clockwise; only meaningful for POX_SHAPE_TRIANGLE */
  PoxShape shape;
  PoxColor color;
} PoxInstance;

typedef enum {
  POX_RELEASE_UNIFORM = 0, /* alpha fades, tail keeps length        */
  POX_RELEASE_RETRACT,     /* tail shrinks toward head              */
  POX_RELEASE_SPREAD,      /* tail blocks spread apart              */
  POX_RELEASE_GROW,        /* tail extends / thickness grows        */
  POX_RELEASE_ALL,         /* everything shrinks, head included     */
} PoxReleaseMode;

typedef enum {
  POX_EDGE_TOP = 0,
  POX_EDGE_RIGHT,
  POX_EDGE_BOTTOM,
  POX_EDGE_LEFT,
} PoxEdge;

/* High-level emission pattern for an edge stream — the per-preset identity.
 * AMBIENT/FIREWORKS use the auto-burst fan; the geometric kinds run a looping
 * timeline; SCROLL loops an overscroll beam; NONE emits nothing continuous.
 * LASER..CHARGE are the expanded arcade/loader set (all geometric-timeline). */
typedef enum {
  POX_KIND_NONE = 0,
  POX_KIND_AMBIENT,
  POX_KIND_FIREWORKS,
  POX_KIND_CORNERS,
  POX_KIND_PULSE_OUT,
  POX_KIND_ROTATE,
  POX_KIND_PING_PONG,
  POX_KIND_SCROLL,
  POX_KIND_LASER,       /* rapid-fire bolts streaming along one edge */
  POX_KIND_TRACER,      /* evenly-spaced bolts circling the perimeter */
  POX_KIND_COMET,       /* one long-tailed traveler lapping the perimeter */
  POX_KIND_SPINNER,     /* a rotating arc that grows then shrinks each lap */
  POX_KIND_RIPPLE,      /* a pulse races both ways and collides at the far side */
  POX_KIND_CHARGE,      /* particles implode to a point, then fire back out */
  POX_KIND_SPREAD,      /* a volley of bolts fanning out from a point */
  POX_KIND_RADAR,       /* a bright wedge sweeps over a dim full ring */
  POX_KIND_COUNTERSPIN, /* two trails crossing in opposite directions */
  POX_KIND_SNAKE,       /* a contiguous solid body crawling the perimeter */
  POX_KIND_BREATHE,     /* the whole outline glows up and down, no travel */
  POX_KIND_STROBE,      /* the whole outline blinks on/off on a beat */
  POX_KIND_FIREFLIES,   /* sparse blocks glimmering on/off at fixed spots */
} PoxKind;

/* Tunable parameters for a particle stream (ported from the edge engine). */
typedef struct {
  float           speed;            /* speed multiplier            */
  int             thickness;        /* block size in px            */
  float           tail_length;      /* tail length multiplier      */
  float           pulse_depth;      /* shimmer intensity 0..1      */
  float           pulse_speed;      /* shimmer wave speed          */
  float           env_attack;       /* grow-in fraction 0..0.5     */
  float           env_release;      /* fade-out fraction 0..0.5    */
  int             env_curve;        /* 1 concave, 2 linear, 3 convex */
  PoxReleaseMode  release_mode;
  PoxShape        shape;
  int             gap;              /* 0 solid, 1 gapped           */
  float           thk_attack;
  float           thk_release;
  int             thk_curve;
  PoxReleaseMode  thk_release_mode;
} PoxTunables;

/* Fill `t` with sensible defaults (matches the engine's ambient look). */
void pox_tunables_default (PoxTunables *t);

/* ---- presets (canonical seed tunables + name->kind) ---------------------- */
/* The built-in presets: the single source of truth for seed tunables and the
 * name->emission-kind mapping, shared by the engine, the configurator and every
 * compositor backend so no one keeps a private copy. */
int         pox_preset_count    (void);                  /* number of presets */
const char *pox_preset_name     (int id);                /* display name, or NULL */
/* Copy preset `name`'s seed tunables into `out`; returns 1 if found, else 0.
 * "none" is accepted (its disabled seed) even though it is not listed above. */
int         pox_preset_tunables (const char *name, PoxTunables *out);
/* Emission kind for a preset name. "none" -> POX_KIND_NONE; an unknown name ->
 * POX_KIND_AMBIENT (the historical fallback). */
PoxKind     pox_kind_for_preset (const char *name);

/* ---- colour palettes (burst + particle-preset colours) ---- */

/* Max colours in any one palette. */
#define POX_PALETTE_MAX 8

/* Built-in named palettes every emission kind can sample from — ambient/fireworks
 * bursts per burst, and the geometric/scroll presets per segment or loop cycle.
 * These are static data (no engine needed) so a configurator can list + preview
 * them. Index 0 is "Muted" — the historical default; ids are append-only so a
 * stored palette index keeps pointing at the same colours across releases. */
int         pox_palette_count  (void);                 /* number of built-ins */
const char *pox_palette_name   (int id);               /* display name, or NULL if out of range */
/* Copy palette `id`'s colours into `out` (up to `max`); returns the count, 0 if
 * `id` is out of range. */
int         pox_palette_colors (int id, PoxColor *out, int max);

/* ---- simulation engine ---- */

typedef struct PoxEngine PoxEngine;

PoxEngine *pox_engine_new  (void);
void       pox_engine_free (PoxEngine *e);

/* Surface being framed, in pixels, plus integer scale factor for HiDPI. */
void pox_engine_set_surface  (PoxEngine *e, int width, int height, int scale);

/* Window corner rounding, in surface pixels: `top` rounds the two top corners,
 * `bottom` the two bottom corners — so a host can match KDE (top corners only) or
 * GNOME (all corners). 0 (the default) keeps square corners. Each is clamped to
 * <= min(width,height)/2. The whole particle ring follows the rounded perimeter:
 * every preset, the ambient/fireworks bursts, the overscroll beam and the ring. */
void pox_engine_set_corner_radius (PoxEngine *e, int top, int bottom);

/* Restrict the ring to a subset of edges: each arg is 1 = draw on that edge,
 * 0 = skip it. The default (all 1) is the full perimeter. Intended for surfaces
 * docked to a screen border — a desktop panel — where the edges flush against
 * the border should carry no particles and only the interior-facing edge(s)
 * (and any sides, for a non-spanning or floating panel) get the ring. The host
 * decides which edges face the interior (panel geometry vs. screen geometry). */
void pox_engine_set_edge_mask (PoxEngine *e, int top, int right, int bottom, int left);

/* Give this engine its own random phase + RNG stream from `seed`. Engines with
 * distinct seeds run their loops and auto-bursts on independent clocks — the
 * phase sets how long a (re)started animation waits before its first pass — so
 * two objects created in the same frame (e.g. the panel and the active-window
 * ring) don't animate in lockstep. Call once before set_kind(). The seed is mixed
 * internally, so a simple per-object counter is fine. Not calling this leaves
 * the engine on the legacy fixed seed / zero phase. */
void pox_engine_set_seed (PoxEngine *e, unsigned seed);

/* Tunables for the ambient/global stream. Copied; caller keeps ownership. */
void pox_engine_set_tunables (PoxEngine *e, const PoxTunables *t);

/* Ambient mode: when enabled, the engine continuously auto-fires bursts from
 * random perimeter points (the default "alive" look), coloured by the active
 * palette (see pox_engine_set_palette). */
void pox_engine_set_ambient (PoxEngine *e, int enabled);

/* Choose which built-in palette (see pox_palette_count) every emission kind
 * samples — bursts per burst, geometric/scroll presets per segment or loop
 * cycle. Out-of-range ids are ignored. Default is palette 0 ("Muted"). */
void pox_engine_set_palette (PoxEngine *e, int id);

/* Set an arbitrary burst palette directly (e.g. a single solid colour from a
 * per-app override). Copies up to POX_PALETTE_MAX colours; n <= 0 resets to the
 * built-in default. */
void pox_engine_set_palette_colors (PoxEngine *e, const PoxColor *cols, int n);

/* Select the emission pattern (see PoxKind). `reverse` sets travel direction for
 * the geometric kinds: 0 forward, 1 reverse, 2 loop (alternate direction on every
 * cycle). `color` tints them (a < 0 => engine default). Call AFTER
 * pox_engine_set_tunables: the geometric kinds snapshot the current tunables and
 * derive their loop duration from tunable speed. Toggles ambient mode to match
 * the kind, so callers need not manage pox_engine_set_ambient() separately. */
void pox_engine_set_kind    (PoxEngine *e, PoxKind kind, int reverse, PoxColor color);

/* Clean starts and finishes. An animation never pops on or off part-way:
 *
 * pox_engine_start — (re)start the configured kind from the beginning (set_kind
 *   does this too). Anything in flight is dropped, so call it when nothing of this
 *   engine is on screen — e.g. its window reappears after being hidden. The first
 *   pass begins after a short per-engine lead-in, at the TOP of the pass, fading
 *   in.
 * pox_engine_finish — wind down: start nothing new (no new pass, volley or beam)
 *   and let what is in flight play out where it is — a pass with a real end runs
 *   to it, bursts finish their life, endlessly-looping kinds keep moving as they
 *   fade — fading to zero wherever the motion itself doesn't. `max_s` > 0 caps
 *   how long that may take (it then fades out within max_s); <= 0 lets it run its
 *   course. pox_engine_active() turns 0 once it is all gone. Calling it again can
 *   only shorten a wind-down.
 * pox_engine_resume — cancel a wind-down that has not finished yet: the animation
 *   carries on from where it is (fading back up) instead of restarting; if it had
 *   already ended, this is pox_engine_start. */
void pox_engine_start  (PoxEngine *e);
void pox_engine_finish (PoxEngine *e, double max_s);
void pox_engine_resume (PoxEngine *e);

/* Fire a burst at perimeter position `pos` (0..1 clockwise from top-left). */
void pox_engine_burst        (PoxEngine *e, float pos, PoxColor color);

/* Overscroll-style beam on an edge; progress 0..1, or <0 to clear. For hosts
 * that drive the progress themselves frame by frame. */
void pox_engine_overscroll   (PoxEngine *e, PoxEdge edge, float progress, PoxColor color);

/* Fire a self-animating overscroll beam on an edge: the engine runs the progress
 * timeline internally, so the host only triggers it once (like a tap). */
void pox_engine_fire_overscroll (PoxEngine *e, PoxEdge edge, PoxColor color);

/* Advance the sim by `dt` seconds and write up to `cap` instances into `out`.
 * Returns the count written (<= cap; excess is dropped under the draw budget).
 * This is the renderer-agnostic hand-off. A `dt` over 0.1 s is treated as 0.1 s:
 * a gap that long means the host was idle, and the animation should resume, not
 * leap ahead. */
size_t pox_engine_tick       (PoxEngine *e, double dt, PoxInstance *out, size_t cap);

/* Nonzero while anything is still animating — lets the host park its frame loop
 * (and the compositor stop waking us) when idle. */
int pox_engine_active        (const PoxEngine *e);

#ifdef __cplusplus
}
#endif
