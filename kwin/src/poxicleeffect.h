/* poxicleeffect.h
 *
 * KWin (Plasma 6, Wayland) binary OpenGL effect that draws poxicle edge
 * particles per window. It reuses poxicle's simulation core and GLES renderer
 * through the bring-your-own-context path (pox_gl_render_mvp), driven by KWin's
 * own projection matrix. No poxicle-wl / subsurface here — KWin owns the surface
 * and the GL context.
 *
 * See poxicle/docs/kwin-effect-handoff.md for the full design + milestones.
 */
#pragma once

#include <effect/effect.h>
#include <core/region.h>

#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <QRectF>
#include <QDBusUnixFileDescriptor>

#include <poxicle.h>
#include <poxicle-gl.h>

#include "poxbridge.h"
#include "poxconfig.h"

class PoxicleEffect : public KWin::Effect
{
    Q_OBJECT
    // Export the scriptable Register/Unregister/Wake slots under the interface
    // name the producer calls. MUST equal POX_BRIDGE_IFACE in poxbridge.h — a
    // literal because MOC processes Q_CLASSINFO and macro expansion there is
    // unreliable. Without this, QtDBus names the interface after the C++ class
    // and calls to org.ninez.PoxicleBridge fail with UnknownInterface.
    Q_CLASSINFO("D-Bus Interface", "org.ninez.PoxicleBridge")

public:
    PoxicleEffect();
    ~PoxicleEffect() override;

    void prePaintScreen(KWin::ScreenPrePaintData &data) override;
    bool paintWindow(const KWin::RenderTarget &renderTarget,
                     const KWin::RenderViewport &viewport,
                     KWin::EffectWindow *w, int mask,
                     const KWin::Region &deviceRegion,
                     KWin::WindowPaintData &data) override;
    void postPaintScreen() override;
    bool isActive() const override;
    void reconfigure(ReconfigureFlags flags) override;

    // Late in the chain so our per-window draw lands over that window's own
    // content (windows stacked above are painted afterwards and occlude it).
    int requestedEffectChainPosition() const override { return 90; }

    // D-Bus org.ninez.PoxicleBridge — the producer side of external-source mode.
    // A Wayland client (Chiguiro) that runs its own sim hands the effect a memfd
    // (Register), then writes ready-to-draw instances into it each frame; the
    // effect positions + draws them on the client's window. Scriptable so they
    // are reachable over the session bus; see poxbridge.h for the protocol.
public Q_SLOTS:
    Q_SCRIPTABLE bool Register(int pid, const QDBusUnixFileDescriptor &shm);
    Q_SCRIPTABLE void Unregister(int pid);
    Q_SCRIPTABLE void Wake(int pid);   // un-park the repaint loop on idle->active

private Q_SLOTS:
    void slotWindowAdded(KWin::EffectWindow *w);
    void slotWindowClosed(KWin::EffectWindow *w);
    void slotWindowActivated(KWin::EffectWindow *w);
    void slotMinimizedChanged(KWin::EffectWindow *w);   // arm the hold on un-minimize
    void slotShowingDesktopChanged(bool showing);       // arm the hold on un-hide

private:
    struct WinFx {
        PoxEngine *engine = nullptr;
        QRectF     geom;                       // last frameGeometry (logical coords)
        PoxColor   color { -1, -1, -1, -1 };   // per-app particle color; a<0 = none
        bool       isPanel = false;            // a dock: ring only on interior-facing edges
        bool       restart = false;            // was off screen: restart cleanly when back
        std::vector<PoxInstance> instances;    // this frame's particles, global logical coords
    };

    // An engine drawn around ONE window. The live focus overlay (m_overlay) rides
    // the focused window. When focus moves it is wound down (pox_engine_finish) and
    // parked in m_draining, where it keeps drawing on the window it started on until
    // its current pass has played out; the newly focused window gets its own engine,
    // which starts cleanly at the top of a pass. A config reload parks the old
    // per-app engines there too, so they fade rather than cut.
    struct Ring {
        KWin::EffectWindow      *window = nullptr;
        PoxEngine               *engine = nullptr;
        QRectF                   geom;             // last frameGeometry (logical coords)
        bool                     restart = false;  // as WinFx::restart
        bool                     revivable = true; // refocus may resume it (false: stale config)
        std::vector<PoxInstance> instances;        // this frame's particles, global logical coords
    };

    // One registered external-source stream (producer pid -> shared region). The
    // instances come from the mapped memfd, NOT a local engine; the effect just
    // offsets them by the bound window's rect and draws them.
    struct ExtStream {
        int                      fd = -1;       // dup'd memfd (owned; closed on drop)
        PoxBridgeHeader         *hdr = nullptr; // mmap base (read-only)
        size_t                   mapSize = 0;
        uint32_t                 capacity = 0;
        uint32_t                 lastSeq = 0;   // last seqlock value drawn
        int                      idle = 0;      // consecutive polls with no new frame
        KWin::EffectWindow      *window = nullptr;  // bound window (null = unbound)
        QRectF                   geom;          // bound window geometry (logical)
        std::vector<PoxInstance> instances;     // this frame, global logical coords
    };

    // Per-window un-minimize / un-hide hold. A window restoring from minimized or
    // Show-Desktop plays an animation (Magic Lamp, Squash, …) while we'd otherwise
    // draw its ring at the settled frameGeometry — snapping in over the still-moving
    // window. Keyed by EffectWindow (NOT by source) so it covers per-app, overlay
    // and stream particles alike, and survives a producer re-registering its stream
    // across the minimize. Armed from KWin's own state-change signals.
    struct Restore {
        std::chrono::milliseconds until{0};   // hold until this present-time (0 = inactive)
        bool                      sawScale = false;  // a foreign affine transform was seen
    };

    bool eligible(KWin::EffectWindow *w) const;   // a window type we ever decorate
    bool visible(KWin::EffectWindow *w) const;    // on current desktop, not minimized
    // For a dock: set the engine's edge mask so the ring only draws on edges that
    // face the screen interior (a gap from the screen border), not the edges flush
    // against it. Floating panel => all four; top panel spanning the width => only
    // the bottom; etc. Derived from the panel's geometry vs. its screen's.
    void applyPanelEdgeMask(KWin::EffectWindow *w, PoxEngine *e) const;
    void maybeAttach(KWin::EffectWindow *w);
    void detach(KWin::EffectWindow *w);

    // Focus overlay lifecycle (see Ring).
    void startOverlay(KWin::EffectWindow *w);     // live overlay on w: resume its draining one, else fresh
    void retire(Ring ring, double maxSeconds, bool revivable);  // wind a ring down in place
    void freeRing(Ring &ring);                    // drop a ring now (repaints its band clear)
    // Off screen this frame: hidden, in a restore hold, drawn under a foreign
    // transform last frame (m_held), or replaced by a fullscreen effect (Overview…).
    bool offscreen(KWin::EffectWindow *w, const std::unordered_set<KWin::EffectWindow *> &held) const;
    // Tick one engine for a window at geometry g into global-coord instances.
    void tickInto(PoxEngine *e, const QRectF &g, double dt, std::vector<PoxInstance> &out);
    // Add one ring's drawn particles (or a keep-alive pixel if running) to m_damage.
    void noteDamage(const QRectF &geom, const std::vector<PoxInstance> &insts, bool running);

    void armRestore(KWin::EffectWindow *w);       // start an un-minimize/un-hide hold on w
    bool restoreHeld(KWin::EffectWindow *w) const;// true while w's timed (non-affine) hold runs

    void ensureScratch(const QRectF &g);          // grow m_scratch to hold one full ring for geom g

    // External-source helpers.
    void        bindStreams();                    // bind unbound streams to a pid-matched window
    void        dropStream(int pid);              // unmap + close + erase a registered stream
    ExtStream  *streamFor(KWin::EffectWindow *w); // the stream bound to w, or null
    bool        streamClaims(KWin::EffectWindow *w) const;  // some stream owns w

    std::unordered_map<KWin::EffectWindow *, WinFx> m_windows;
    std::unordered_map<int, ExtStream>              m_streams;   // keyed by producer pid
    std::unordered_map<KWin::EffectWindow *, Restore> m_restore; // un-minimize/un-hide holds
    std::vector<PoxInstance>  m_scratch;    // one window's per-frame tick output
    std::vector<PoxInstance>  m_streamScratch;  // one stream's per-frame shm read
    std::vector<PoxInstance>  m_batch;      // one window's layers, gathered for a single draw
    PoxGL                    *m_gl = nullptr;
    PoxConfig                 m_config;
    std::chrono::milliseconds m_lastPresent{0};
    // Where this frame's particles are (logical): added to the frame's paint
    // region in prePaintScreen, queued as the next frame's repaint in postPaintScreen.
    KWin::Region              m_damage;
    unsigned                  m_seedSeq = 0;   // per-engine seed source: every engine de-syncs

    // Focus-following "active window" overlay: drawn on whichever window has focus,
    // ON TOP of that window's own per-app particles (independent layers). Null
    // engine => no Active rule configured, or nothing eligible focused.
    KWin::EffectWindow       *m_activeWindow = nullptr;
    PoxResolved               m_activeResolved;
    Ring                      m_overlay;     // live overlay on m_activeWindow
    std::vector<Ring>         m_draining;    // wound-down rings finishing on their own window

    // Windows whose particles paintWindow() declined to draw (foreign transform /
    // restore hold) since the last sim advance; prePaintScreen consumes it.
    std::unordered_set<KWin::EffectWindow *> m_held;
};
