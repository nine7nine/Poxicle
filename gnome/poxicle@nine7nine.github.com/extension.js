// Poxicle — GNOME Shell port of the KWin edge-particle effect.
//
// Two roles, one C engine (gi://Poxicle — no JavaScript sim to keep in sync):
//
//  1. Ambient self-sim. Tracks the focused window, lays a transparent overlay
//     over its frame, and draws each frame's particles on the GPU: a custom
//     Clutter.Actor uploads the engine's vertex blob to a Cogl primitive and
//     draws it in a single pass — no Cairo, no per-frame window-sized CPU surface
//     (which made interactive resize stall).
//
//  2. Bridge receiver. Owns org.ninez.PoxicleBridge so a producer process that
//     runs its OWN sim (e.g. Chiguiro, which alone knows its terminal bell /
//     process / overscroll triggers) can stream ready-to-draw instances over a
//     shared memfd and have the Shell draw them at compositor level — far smoother
//     than the producer's in-app wl_subsurface, which Mutter throttles during
//     resize. Parity with the KWin effect's ExtStream: a streaming window draws
//     its own particles AND still gets the focus-following overlay on top (the
//     stream replaces only that window's own per-app look, never the overlay).
//
// Build/install the binding first (gnome/install.sh runs the engine's
// -Dintrospection target) so gi://Poxicle exposes attach_stream/read_stream_*.

import GLib from 'gi://GLib';
import Gio from 'gi://Gio';
import Meta from 'gi://Meta';
import Clutter from 'gi://Clutter';
import Cogl from 'gi://Cogl';
import GObject from 'gi://GObject';
import St from 'gi://St';
import Pox from 'gi://Poxicle';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const TICK_MS = 16;   // ~60fps; a vsync-locked frame clock is a later refinement.
const VERT_STRIDE = 12;   // poxicle_engine_tick_vertices: f32 x,y + u8 r,g,b,a

// Default time (logical ms) to hold a stream's particles back after its window
// starts un-minimizing, so the ring doesn't snap in at the settled frame_rect while
// Magic Lamp / Burn My Windows is still warping the window up from the panel. The
// live value is user-tunable via poxicle-config ([poxicle] UnminimizeGrace) and read
// from CONFIG_PATH; this is the fallback. Scaled at runtime by St.Settings so it
// tracks the user's animation speed and collapses to 0 when animations are off.
// Mirrors the KWin effect's PoxConfig::unminimizeGraceMs().
const UNMINIMIZE_GRACE_DEFAULT_MS = 350;

// poxicle-config's DE-neutral config — the same file the KWin effect reads. The
// engine resolves and applies it (Pox.Engine.apply_config); we only watch it.
const CONFIG_PATH =
    GLib.build_filenamev([GLib.get_user_config_dir(), 'poxicle', 'poxicle.conf']);

// Cross-process channel a producer uses to hand us its per-frame instances. The
// name/path/iface mirror kwin/src/poxbridge.h so the same producer talks to KWin
// or to us unchanged. Register carries the memfd as a Unix fd ('h').
const BRIDGE_NAME = 'org.ninez.PoxicleBridge';
const BRIDGE_PATH = '/PoxicleBridge';
const BRIDGE_IFACE = `
<node>
  <interface name="org.ninez.PoxicleBridge">
    <method name="Register">
      <arg type="i" name="pid" direction="in"/>
      <arg type="h" name="shm" direction="in"/>
      <arg type="b" name="ok" direction="out"/>
    </method>
    <method name="Unregister">
      <arg type="i" name="pid" direction="in"/>
    </method>
    <method name="Wake">
      <arg type="i" name="pid" direction="in"/>
    </method>
  </interface>
</node>`;

// Custom actor that draws one frame's particles straight on the GPU. The engine
// hands us a ready P2C4 triangle list (premultiplied colours); we wrap it in a
// Cogl attribute buffer and draw a single primitive in the actor's paint pass.
const PoxicleParticleActor = GObject.registerClass(
class PoxicleParticleActor extends Clutter.Actor {
    _init() {
        super._init({reactive: false});   // clicks pass through to the window
        this._bytes = null;
        this._nVerts = 0;
        this._pipeline = null;
        this._failed = false;
    }

    // This frame's GPU-ready vertex blob (from tick_vertices / read_stream_vertices).
    setVertices(bytes, nVerts) {
        this._bytes = nVerts > 0 ? bytes : null;
        this._nVerts = nVerts;
        this.queue_redraw();
    }

    vfunc_paint(paintContext) {
        if (this._failed || !this._nVerts || !this._bytes)
            return;
        try {
            const fb = paintContext.get_framebuffer();
            const ctx = fb.get_context();
            if (!this._pipeline) {
                this._pipeline = Cogl.Pipeline.new(ctx);
                // Premultiplied "over" — the C side premultiplies rgb by alpha.
                this._pipeline.set_blend(
                    'RGBA = ADD(SRC_COLOR, DST_COLOR*(1-SRC_COLOR[A]))');
            }
            const data = this._bytes.get_data();   // Uint8Array, VERT_STRIDE/vertex
            const vbuf = Cogl.AttributeBuffer.new(ctx, data);
            const attrs = [
                Cogl.Attribute.new(vbuf, 'cogl_position_in',
                    VERT_STRIDE, 0, 2, Cogl.AttributeType.FLOAT),
                Cogl.Attribute.new(vbuf, 'cogl_color_in',
                    VERT_STRIDE, 8, 4, Cogl.AttributeType.UNSIGNED_BYTE),
            ];
            const prim = Cogl.Primitive.new_with_attributes(
                Cogl.VerticesMode.TRIANGLES, this._nVerts, attrs);
            prim.draw(fb, this._pipeline);
        } catch (e) {
            // Report once, then stay quiet — don't spam the shell log per frame.
            this._failed = true;
            logError(e, 'Poxicle: GPU paint failed; overlay disabled');
        }
    }
});

// A config reload replaces the focus ring with the new look. The old ring still
// fades out (never cuts), just faster than a focus change — which lets the old
// window's ring play its whole pass out. Mirrors the KWin effect.
const RECONFIG_FADE_S = 0.3;

const nVertsOf = bytes => (bytes.get_size() / VERT_STRIDE) | 0;
const isNormal = win =>
    !!win && win.get_window_type() === Meta.WindowType.NORMAL;
// Is the window showing right now? A ring on a window that isn't pauses (and
// restarts cleanly when it's back) or, if it was winding down anyway, is dropped.
const onScreen = win =>
    !win.minimized && !win.is_fullscreen() &&
    win.located_on_workspace(global.workspace_manager.get_active_workspace());

export default class PoxicleExtension extends Extension {
    enable() {
        // --- ambient self-sim (focused window) ---
        // One ring (engine + GPU actor) per window it draws on. The live ring rides
        // the focused window; when focus moves it winds down in place
        // (engine.finish) and keeps drawing on the window it started on until its
        // pass has played out, while the newly focused window gets a fresh ring
        // that starts cleanly from the top. Parity with the KWin effect.
        this._ring = null;     // {win, engine, actor, signals, revivable, restart}
        this._fading = [];     // rings winding down on their own window
        // Give every locally-simulated engine its own phase/RNG so independent
        // objects don't animate in lockstep (parity with the KWin effect).
        this._seedSeq = 0;

        // --- desktop panel ring (GNOME top bar) — parity with the KWin Panel target ---
        // Its own engine on its own clock; interior-facing edges only; sharp corners.
        this._panelEngine = new Pox.Engine();
        this._panelEngine.set_seed(++this._seedSeq);
        this._panelArea = new PoxicleParticleActor();
        this._panelGeom = {x: -1, y: -1, w: -1, h: -1};
        this._panelSignals = [];

        this._display = global.display;
        this._focusId = this._display.connect('notify::focus-window',
            () => this._onFocus());

        // Live-reload when poxicle-config saves the neutral config file.
        this._readGrace();
        this._cfgMonitor = Gio.File.new_for_path(CONFIG_PATH)
            .monitor_file(Gio.FileMonitorFlags.WATCH_MOVES, null);
        this._cfgMonitor.connect('changed', () => {
            this._readGrace();
            this._reloadFocus();
            this._retargetPanel();
        });

        // A monitor change moves/resizes the panel and its screen, flipping which
        // edges face the interior — re-evaluate the panel ring then.
        this._panelSignals.push([Main.layoutManager,
            Main.layoutManager.connect('monitors-changed', () => this._retargetPanel())]);

        this._onFocus();
        this._retargetPanel();

        // --- bridge receiver (producer streams) ---
        this._streams = new Map();   // pid -> {pid, engine, actor, win, winSignals}
        this._dbus = Gio.DBusExportedObject.wrapJSObject(BRIDGE_IFACE, this);
        this._dbus.export(Gio.DBus.session, BRIDGE_PATH);
        this._nameId = Gio.bus_own_name(
            Gio.BusType.SESSION, BRIDGE_NAME, Gio.BusNameOwnerFlags.REPLACE,
            null, null, null);

        // One clock drives both roles.
        this._timer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, TICK_MS, () => {
            this._tick();
            return GLib.SOURCE_CONTINUE;
        });
    }

    disable() {
        if (this._timer) {
            GLib.source_remove(this._timer);
            this._timer = 0;
        }

        if (this._nameId) {
            Gio.bus_unown_name(this._nameId);
            this._nameId = 0;
        }
        this._dbus?.unexport();
        this._dbus = null;
        for (const pid of [...this._streams.keys()])
            this._dropStream(pid, /*retarget=*/ false);
        this._streams = null;

        if (this._focusId) {
            this._display.disconnect(this._focusId);
            this._focusId = 0;
        }
        this._cfgMonitor?.cancel();
        this._cfgMonitor = null;
        for (const r of [this._ring, ...this._fading ?? []]) {
            if (r)
                this._destroyRing(r);
        }
        this._ring = null;
        this._fading = null;

        for (const [obj, id] of this._panelSignals ?? [])
            obj.disconnect(id);
        this._panelSignals = null;
        this._untrackPanel();
        this._panelArea?.destroy();
        this._panelArea = null;
        this._panelEngine = null;

        this._display = null;
    }

    // Read the user-tunable un-minimize grace from poxicle-config's neutral
    // config (the same file the KWin effect reads). Missing/invalid => default.
    _readGrace() {
        let ms = UNMINIMIZE_GRACE_DEFAULT_MS;
        try {
            const kf = new GLib.KeyFile();
            kf.load_from_file(CONFIG_PATH, GLib.KeyFileFlags.NONE);
            if (kf.has_group('poxicle') && kf.has_key('poxicle', 'UnminimizeGrace'))
                ms = kf.get_integer('poxicle', 'UnminimizeGrace');
        } catch (_e) {
            // no config yet / unreadable -> keep the default
        }
        this._graceMs = Math.max(0, Math.min(2000, ms));
    }

    // ---- ambient self-sim: focus ring lifecycle ----

    _onFocus() {
        const win = this._display?.focus_window;
        const next = isNormal(win) ? win : null;
        if ((this._ring?.win ?? null) === next)
            return;   // same window refocused — nothing to restart
        // The old ring's animation finishes on the window it started on; the new
        // window's starts cleanly from the top. Nothing fires on focus itself.
        // A streaming window (e.g. Chiguiro) still gets the ring on TOP of its own
        // streamed particles — parity with the KWin effect.
        const old = this._ring;
        this._ring = null;
        this._retire(old, 0, true);
        this._startRing(next);
    }

    // Config changed: bring the new look in fresh; the old rings fade out quickly
    // and can't be revived (their look is stale).
    _reloadFocus() {
        for (const f of this._fading) {
            f.revivable = false;
            f.engine.finish(RECONFIG_FADE_S);
        }
        const old = this._ring;
        this._ring = null;
        this._retire(old, RECONFIG_FADE_S, false);
        const win = this._display?.focus_window;
        this._startRing(isNormal(win) ? win : null);
    }

    _startRing(win) {
        if (!win)
            return;
        // Focus came straight back before this window's old ring finished: pick
        // it back up where it is rather than stack a second animation on it.
        const i = this._fading.findIndex(f => f.win === win && f.revivable);
        if (i >= 0) {
            const [r] = this._fading.splice(i, 1);
            r.engine.resume();
            this._ring = r;
            return;
        }

        const engine = new Pox.Engine();
        engine.set_seed(++this._seedSeq);   // own clock + own start lead-in
        // Resolve + apply the whole look (preset, its stored parameter edits, the
        // per-app override columns, palette, reverse) in the engine — parity with
        // the KWin effect. false => this window draws nothing. Applying arms the
        // engine: its first pass starts from the top after a short lead-in.
        if (!engine.apply_config(win.get_wm_class()))
            return;

        const r = {win, engine, actor: new PoxicleParticleActor(), signals: [],
                   revivable: true, restart: false};
        for (const sig of ['position-changed', 'size-changed'])
            r.signals.push(win.connect(sig, () => this._placeRing(r)));
        r.signals.push(win.connect('unmanaged', () => this._dropRing(r)));
        global.window_group.add_child(r.actor);
        this._placeRing(r);
        this._ring = r;
    }

    // Wind a ring down in place (maxSeconds > 0 caps it). A ring whose window
    // isn't showing has nothing to finish, so it goes straight away.
    _retire(r, maxSeconds, revivable) {
        if (!r)
            return;
        if (r.restart || !onScreen(r.win)) {
            this._destroyRing(r);
            return;
        }
        r.engine.finish(maxSeconds);
        r.revivable = revivable;
        this._fading.push(r);
    }

    _dropRing(r) {
        if (this._ring === r)
            this._ring = null;
        this._fading = this._fading.filter(f => f !== r);
        this._destroyRing(r);
    }

    _destroyRing(r) {
        for (const id of r.signals)
            r.win.disconnect(id);
        r.signals = [];
        r.actor.destroy();
    }

    _placeRing(r) {
        const rect = r.win.get_frame_rect();   // frame-local origin == engine origin
        r.actor.set_position(rect.x, rect.y);
        r.actor.set_size(rect.width, rect.height);
        r.engine.set_surface(rect.width, rect.height, 1);
    }

    // Keep a ring directly above its own window actor, so windows stacked over
    // it (e.g. the newly focused one, over a ring still finishing beneath it)
    // occlude its particles — parity with the KWin effect's per-window paint.
    _stackRing(r) {
        const wa = r.win.get_compositor_private();
        const parent = wa?.get_parent();
        if (parent && parent === r.actor.get_parent() && wa.get_next_sibling() !== r.actor)
            parent.set_child_above_sibling(r.actor, wa);
    }

    // Advance one ring a frame and hand its particles to the GPU actor.
    _drawRing(r) {
        this._stackRing(r);
        const bytes = r.engine.tick_vertices(TICK_MS / 1000);
        r.actor.setVertices(bytes, nVertsOf(bytes));
    }

    // ---- desktop panel ring (GNOME top bar) ----
    //
    // The GNOME equivalent of the KWin effect's Panel target. The shell's top bar
    // (Main.layoutManager.panelBox) is chrome, not a Meta.Window, so we ride it
    // directly: a sibling overlay in uiGroup, sized to the panel, drawing the ring
    // only on edges that face the screen interior (the engine's edge_mask, set from
    // panel-vs-monitor geometry), with sharp corners. Geometry is polled per-tick
    // (cheap) so it follows panel resize / monitor changes without extra signals.

    _untrackPanel() {
        const parent = this._panelArea?.get_parent();
        if (parent)
            parent.remove_child(this._panelArea);
    }

    _retargetPanel() {
        if (!this._panelEngine || !this._panelArea)
            return;
        // Resolve the Panel target from the shared config. Disabled / "none" /
        // no config => tear the ring down. apply_panel_config keeps sharp corners
        // (it deliberately ignores the window corner-rounding keys) — parity with
        // the KWin effect, which never rounds the panel.
        if (!this._panelEngine.apply_panel_config()) {
            this._untrackPanel();
            return;
        }
        if (!this._panelArea.get_parent())
            Main.layoutManager.uiGroup.add_child(this._panelArea);
        this._panelGeom = {x: -1, y: -1, w: -1, h: -1};   // force a re-place next tick
    }

    // Light only the panel edges that face the screen interior — a gap between the
    // panel edge and the matching monitor border. Top full-width bar => bottom edge
    // only; a centred/floating panel adds its sides. Mirrors applyPanelEdgeMask().
    _applyPanelEdgeMask(x, y, w, h) {
        let top = 1, right = 1, bottom = 1, left = 1;
        const m = Main.layoutManager.primaryMonitor;
        if (m) {
            const eps = 1;
            top    = (y > m.y + eps) ? 1 : 0;
            left   = (x > m.x + eps) ? 1 : 0;
            right  = (x + w < m.x + m.width - eps) ? 1 : 0;
            bottom = (y + h < m.y + m.height - eps) ? 1 : 0;
        }
        this._panelEngine.set_edge_mask(top, right, bottom, left);
    }

    _tickPanel() {
        if (!this._panelEngine || !this._panelArea?.get_parent())
            return;
        const pb = Main.layoutManager.panelBox;
        // The shell hides the panel under fullscreen windows; follow it (this is also
        // how the panel ring honours "no ring on fullscreen" — the bar is gone).
        if (!pb || !pb.visible) {
            if (this._panelArea.visible)
                this._panelArea.hide();
            this._panelRestart = true;
            return;
        }
        const a = pb.get_allocation_box();
        const x = a.x1, y = a.y1, w = a.x2 - a.x1, h = a.y2 - a.y1;
        if (w <= 0 || h <= 0)
            return;   // not allocated yet
        if (x !== this._panelGeom.x || y !== this._panelGeom.y ||
            w !== this._panelGeom.w || h !== this._panelGeom.h) {
            this._panelGeom = {x, y, w, h};
            this._panelArea.set_position(x, y);
            this._panelArea.set_size(w, h);
            this._panelEngine.set_surface(w, h, 1);
            this._applyPanelEdgeMask(x, y, w, h);
        }
        if (!this._panelArea.visible)
            this._panelArea.show();
        if (this._panelRestart) {
            // Back from hidden: start from the top of a pass, not mid-animation.
            this._panelEngine.start();
            this._panelRestart = false;
        }
        const bytes = this._panelEngine.tick_vertices(TICK_MS / 1000);
        this._panelArea.setVertices(bytes, nVertsOf(bytes));
    }

    // ---- bridge receiver: D-Bus methods (called by the wrapped object) ----

    // Register carries a Unix fd, so it must be handled async to reach the
    // message's fd list (the plain wrapped-method path can't carry fds).
    RegisterAsync(params, invocation) {
        const [pid, handle] = params;
        let ok = false;
        try {
            const fdList = invocation.get_message().get_unix_fd_list();
            const fd = fdList ? fdList.get(handle) : -1;   // dup'd; we own it now
            ok = this._onRegister(pid, fd);
        } catch (e) {
            logError(e, 'Poxicle bridge: Register failed');
        }
        invocation.return_value(new GLib.Variant('(b)', [ok]));
    }

    Unregister(pid) {
        this._dropStream(pid);
    }

    Wake(_pid) {
        // The clock polls every stream each tick, so an idle->active edge needs no
        // explicit un-park here. Kept for protocol parity with the KWin effect.
    }

    // ---- bridge receiver: stream lifecycle ----

    _onRegister(pid, fd) {
        if (pid <= 0 || fd < 0) {
            if (fd >= 0)
                GLib.close(fd);   // attach_stream would have taken it; bail cleanly
            return false;
        }

        const engine = new Pox.Engine();
        if (!engine.attach_stream(fd))   // takes ownership of fd and closes it
            return false;

        this._dropStream(pid, /*retarget=*/ false);   // replace prior (producer respawn)

        const s = {pid, engine, actor: new PoxicleParticleActor(), win: null,
                   winSignals: [], wasMinimized: false, suppressUntil: 0};
        this._streams.set(pid, s);
        this._bindWindow(s);

        // Leave any focus-following overlay in place: a streaming window keeps the
        // active-window overlay on top of its stream (parity with the KWin effect).
        return true;
    }

    _dropStream(pid, retarget = true) {
        const s = this._streams?.get(pid);
        if (!s)
            return;
        for (const [obj, id] of s.winSignals)
            obj.disconnect(id);
        const parent = s.actor.get_parent();
        if (parent)
            parent.remove_child(s.actor);
        s.actor.destroy();
        s.engine.detach_stream();
        this._streams.delete(pid);
        // Refresh the focus ring's target now the stream is gone (the ring tracks
        // focus independently, so this is just a defensive re-aim).
        if (retarget)
            this._onFocus();
    }

    // Bind the stream to the first eligible window with a matching pid. The window
    // may not exist yet at Register time; _tick retries until it appears.
    _bindWindow(s) {
        if (s.win)
            return true;
        for (const a of global.get_window_actors()) {
            const w = a.meta_window;
            if (!w || w.get_pid() !== s.pid || !isNormal(w))
                continue;
            s.win = w;
            for (const sig of ['position-changed', 'size-changed'])
                s.winSignals.push([w, w.connect(sig, () => this._placeStream(s))]);
            s.winSignals.push([w, w.connect('unmanaged', () => this._dropStream(s.pid))]);
            global.window_group.add_child(s.actor);
            this._placeStream(s);
            return true;
        }
        return false;
    }

    _placeStream(s) {
        if (!s.win)
            return;
        const r = s.win.get_frame_rect();   // producer streams frame-local coords
        s.actor.set_position(r.x, r.y);
        s.actor.set_size(r.width, r.height);
    }

    // ---- frame loop ----

    _tick() {
        // Focus ring. A window that isn't showing — fullscreen (the ring would
        // draw over edge-to-edge content), minimized, on another workspace — gets
        // no ring and its sim pauses; when it's back the ring restarts from the
        // top of a pass rather than popping in mid-animation. Gated per-tick so
        // it tracks the state live, mirroring the KWin effect's offscreen().
        const r = this._ring;
        if (r) {
            if (!onScreen(r.win)) {
                if (r.actor.visible)
                    r.actor.hide();
                r.restart = true;
            } else {
                if (!r.actor.visible) {
                    r.actor.show();
                    this._placeRing(r);
                }
                if (r.restart) {
                    r.engine.start();
                    r.restart = false;
                }
                this._drawRing(r);
            }
        }

        // Rings winding down on the window they started on: gone once idle, or as
        // soon as their window stops showing.
        for (const f of [...this._fading]) {
            if (!onScreen(f.win)) {
                this._dropRing(f);
                continue;
            }
            this._drawRing(f);
            if (!f.engine.is_active())
                this._dropRing(f);
        }

        // Desktop panel ring (independent engine; geometry polled here).
        this._tickPanel();

        // Producer streams: draw the latest complete frame. null => no new frame
        // (keep the last); an empty blob => a frame with no particles (clears).
        if (!this._streams)
            return;
        const nowUs = GLib.get_monotonic_time();
        for (const s of this._streams.values()) {
            if (!s.win && !this._bindWindow(s))
                continue;

            // Our actor is a SIBLING of the window actor in window_group, so Mutter's
            // minimize-hide doesn't cover it — without this gate the ring would freeze
            // mid-air where the window was. Hide while minimized; on the un-minimize
            // edge arm a grace so it doesn't snap in at the settled frame_rect over a
            // still-animating window (Magic Lamp / Burn My Windows). Parity with the
            // KWin effect's stream path (visible() + kUnminimizeGraceMs).
            const minimizedNow = !!s.win.minimized;
            if (s.wasMinimized && !minimizedNow) {
                const st = St.Settings.get();
                const factor = st.enable_animations ? st.slow_down_factor : 0;
                s.suppressUntil = nowUs + this._graceMs * 1000 * factor;
            }
            s.wasMinimized = minimizedNow;

            if (minimizedNow || s.win.is_fullscreen() || nowUs < s.suppressUntil) {
                s.actor.hide();
                continue;
            }
            if (!s.actor.visible) {
                s.actor.show();
                this._placeStream(s);   // re-aim at the settled frame_rect after restore
            }

            const bytes = s.engine.read_stream_vertices();
            if (bytes !== null)
                s.actor.setVertices(bytes, nVertsOf(bytes));
        }
    }
}
