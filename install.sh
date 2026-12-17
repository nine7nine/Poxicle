#!/usr/bin/env bash
# Poxicle unified installer — run this after ANY system update.
#
# Rebuilds and reinstalls every Poxicle integration present on THIS machine,
# against the CURRENTLY INSTALLED KWin / GNOME Shell, so nothing goes stale:
#
#   [always] engine + GTK4 configurator (poxicle-config)     — toolkit-agnostic
#   [KWin ]  effect .so + Configure KCM                       — if KWin headers present
#   [GNOME]  Shell extension + GObject-introspection binding  — if gnome-shell present
#
# Run it as YOUR normal user — it uses sudo only for the /usr install steps. If
# you launch it with `sudo`, it re-execs itself back as you (building as root
# leaves root-owned build dirs and severs the link to your session bus, so the
# GNOME enable and the live KWin reload can't reach your desktop).
#
# WHY A CLEAN BUILD IS MANDATORY (the bug this script exists to prevent):
# The KWin effect bakes the compositor version into its plugin factory IID
# (effect.h: EffectPluginFactory_iid = "org.kde.kwin.EffectPluginFactory" +
# KWIN_PLUGIN_VERSION_STRING). KWin's effect ABI has NO cross-release
# compatibility, so KWin loads only a plugin whose baked version byte-matches the
# running compositor. After a KWin update pacman restores config-kwin.h with the
# package-build mtime — OLDER than the cached .o — so an incremental rebuild skips
# the recompile and reships a plugin naming the PREVIOUS KWin, which the updated
# compositor then silently refuses to load. Wiping the build dirs forces a fresh
# compile against the current headers, so the KWin version is always auto-bumped.
#
# The GNOME extension has the analogous pin: metadata.json "shell-version" must
# list the running gnome-shell MAJOR or the shell disables it. This script keeps
# that in sync automatically too.

set -uo pipefail   # NOT -e: attempt every integration independently, summarize at the end.

# ── if launched with sudo, re-exec as the invoking user ─────────────────────
# Build as you; re-acquire root per-install via the sudo calls below. Reconstruct
# the session env so the GNOME enable + live KWin reload reach your desktop.
if [ "$(id -u)" -eq 0 ]; then
    if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
        _uid=$(id -u "$SUDO_USER")
        _home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
        _self=$(readlink -f "$0")
        echo ">> launched with sudo — re-running as $SUDO_USER (root is used only for installs)"
        exec sudo -u "$SUDO_USER" env \
            HOME="$_home" \
            XDG_RUNTIME_DIR="/run/user/$_uid" \
            DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$_uid/bus" \
            "$_self" "$@"
    fi
    echo "Run this as your normal user (it uses sudo where needed), not as root." >&2
    exit 1
fi

cd "$(dirname "$0")"
REPO="$PWD"

# Per-run log dir owned by the running user — never a fixed /tmp path (Arch's
# fs.protected_regular blocks writes to another user's file in a sticky dir).
LOGDIR=$(mktemp -d "${TMPDIR:-/tmp}/poxicle-install.XXXXXX")

say()  { printf '\n\033[1m>> %s\033[0m\n' "$*"; }
warn() { printf '\033[33m!! %s\033[0m\n' "$*" >&2; }

declare -a INSTALLED=() SKIPPED=() FAILED=()

# ── detect what's on this machine ───────────────────────────────────────────
HAVE_KWIN=false;  [ -f /usr/include/kwin/config-kwin.h ] && HAVE_KWIN=true
HAVE_GNOME=false; command -v gnome-shell >/dev/null 2>&1 && HAVE_GNOME=true
say "Poxicle install  —  KWin effect: $HAVE_KWIN   GNOME extension: $HAVE_GNOME   (logs: $LOGDIR)"

# ── clean the build dirs (see header) ───────────────────────────────────────
# sudo, because a previous run under sudo (or the sudo install steps) can leave
# root-owned files in the build trees that a plain rm can't remove. Also primes
# the sudo credential for the install steps below.
sudo rm -rf build-install kwin/build-install build-gir

# ── 1. engine + GTK4 configurator (+ GObject binding when GNOME is present) ──
# One Meson build. Introspection is enabled only when gnome-shell exists, since it
# pulls in gobject-introspection tooling a KDE-only box shouldn't need.
GI_OK=false
INTRO=false; $HAVE_GNOME && INTRO=true
meson_setup() { meson setup build-install --prefix=/usr \
    -Dconfigurator=true -Ddemos=false -Dintrospection="$1"; }

meson_ok=false
say "[meson] configuring engine + poxicle-config (introspection=$INTRO)"
if meson_setup "$INTRO" >"$LOGDIR/meson-setup.log" 2>&1; then
    meson_ok=true
elif $INTRO; then
    warn "introspection setup failed — building without the GNOME binding (see $LOGDIR/meson-setup.log)"
    sudo rm -rf build-install; INTRO=false
    SKIPPED+=("GNOME GObject binding (introspection build deps missing)")
    meson_setup false >"$LOGDIR/meson-setup.log" 2>&1 && meson_ok=true
fi

if $meson_ok && meson compile -C build-install >"$LOGDIR/meson-build.log" 2>&1; then
    say "[meson] installing engine + poxicle-config to /usr (sudo)"
    if sudo meson install -C build-install --only-changed >"$LOGDIR/meson-install.log" 2>&1; then
        INSTALLED+=("poxicle-config (GTK4 configurator)")
        if $INTRO; then GI_OK=true; INSTALLED+=("gi://Poxicle GObject-introspection binding"); fi
    else
        FAILED+=("meson install (sudo) — see $LOGDIR/meson-install.log")
    fi
else
    FAILED+=("engine/configurator build — see $LOGDIR/meson-setup.log & $LOGDIR/meson-build.log")
fi

# ── 2. KWin effect + Configure KCM ──────────────────────────────────────────
if $HAVE_KWIN; then
    kwin_ver=$(kwin_wayland --version 2>/dev/null | grep -o '[0-9][0-9.]*' | head -1)
    say "[kwin] building effect against KWin $kwin_ver"
    # Qt6 plugin dir KWin actually scans on Arch; KDE_INSTALL_PLUGINDIR can
    # otherwise resolve to lib/qt/plugins, which KWin never looks in.
    if cmake -S kwin -B kwin/build-install -DCMAKE_INSTALL_PREFIX=/usr \
            -DKDE_INSTALL_PLUGINDIR=lib/qt6/plugins >"$LOGDIR/kwin-setup.log" 2>&1 \
       && cmake --build kwin/build-install >"$LOGDIR/kwin-build.log" 2>&1; then
        so="kwin/build-install/bin/kwin/effects/plugins/poxicle.so"
        baked=$(strings -a "$so" 2>/dev/null | grep -o 'EffectPluginFactory[0-9][0-9.]*' | head -1 | sed 's/EffectPluginFactory//')
        if [ -n "$baked" ] && [ -n "$kwin_ver" ] && [ "$baked" != "$kwin_ver" ]; then
            # Should never happen with a clean build, but never install a dud.
            FAILED+=("KWin effect (built for $baked but running KWin is $kwin_ver — refusing to install)")
        else
            say "[kwin] installing effect + KCM to /usr (sudo)"
            if sudo cmake --install kwin/build-install >"$LOGDIR/kwin-install.log" 2>&1; then
                # Drop the old single-library plugin (id "poxicle_kwin", now the
                # loader "poxicle" + effect library) and stale copies from the
                # earlier wrong plugin path (pre-fix installs). A copy KWin has
                # loaded stays mapped; removing its file is harmless.
                sudo rm -f /usr/lib/qt6/plugins/kwin/effects/plugins/poxicle_kwin.so \
                           /usr/lib/qt/plugins/kwin/effects/plugins/poxicle_kwin.so \
                           /usr/lib/qt/plugins/kwin/effects/configs/kwin_poxicle_config.so 2>/dev/null || true
                kbuildsycoca6 >/dev/null 2>&1 || true
                INSTALLED+=("KWin effect + Configure KCM (KWin $baked)")
                # Reload it in the running session — the new code runs now, no
                # logout (the loader plugin opens the newest installed effect
                # library on every load; see kwin/src/poxicleloader.cpp).
                if qdbus org.kde.KWin /KWin >/dev/null 2>&1; then
                    if kwin/reload.sh >"$LOGDIR/kwin-reload.log" 2>&1; then
                        say "[kwin] $(tail -1 "$LOGDIR/kwin-reload.log")"
                    else
                        NEED_RELOGIN=1
                        warn "[kwin] installed but not reloaded live — $(tail -1 "$LOGDIR/kwin-reload.log")"
                    fi
                else
                    kwriteconfig6 --file kwinrc --group Plugins --key poxicleEnabled true 2>/dev/null || true
                    kwriteconfig6 --file kwinrc --group Plugins --key poxicle_kwinEnabled --delete 2>/dev/null || true
                fi
            else
                FAILED+=("KWin effect (sudo install) — see $LOGDIR/kwin-install.log")
            fi
        fi
    else
        FAILED+=("KWin effect build — see $LOGDIR/kwin-setup.log & $LOGDIR/kwin-build.log")
    fi
else
    SKIPPED+=("KWin effect (no /usr/include/kwin — KWin dev headers not installed)")
fi

# ── 3. GNOME Shell extension ────────────────────────────────────────────────
if $HAVE_GNOME && $GI_OK; then
    UUID="poxicle@nine7nine.github.com"
    META="gnome/$UUID/metadata.json"
    major=$(gnome-shell --version 2>/dev/null | grep -o '[0-9]\+' | head -1)
    say "[gnome] GNOME Shell major $major — syncing $META shell-version"
    # Auto-bump: ensure the running major is in shell-version, or the shell
    # disables the extension as incompatible after a major GNOME upgrade.
    if [ -n "$major" ] && command -v python3 >/dev/null 2>&1; then
        python3 - "$META" "$major" <<'PY'
import json, sys
path, major = sys.argv[1], sys.argv[2]
with open(path) as f:
    d = json.load(f)
sv = [str(x) for x in d.get("shell-version", [])]
if major not in sv:
    sv.append(major)
    d["shell-version"] = sv
    with open(path, "w") as f:
        json.dump(d, f, indent=2, ensure_ascii=False)
        f.write("\n")
    print("  added %s -> shell-version=%s" % (major, sv))
else:
    print("  shell-version already lists %s" % major)
PY
    else
        warn "couldn't read gnome-shell major or python3 missing — leaving metadata.json as-is."
    fi
    # Link the extension into the user dir (gnome-shell reads the repo copy) + enable.
    DEST="$HOME/.local/share/gnome-shell/extensions/$UUID"
    mkdir -p "$(dirname "$DEST")"
    rm -rf "$DEST"; ln -s "$REPO/gnome/$UUID" "$DEST"
    gnome-extensions enable "$UUID" >/dev/null 2>&1 || true
    INSTALLED+=("GNOME extension (Shell $major) — Wayland needs a re-login to load")
elif $HAVE_GNOME; then
    SKIPPED+=("GNOME extension (its gi://Poxicle binding didn't build — see meson logs above)")
else
    SKIPPED+=("GNOME extension (gnome-shell not installed)")
fi

# ── summary ─────────────────────────────────────────────────────────────────
say "Summary"
for x in "${INSTALLED[@]:-}"; do [ -n "$x" ] && printf '   \033[32m✓ installed:\033[0m %s\n' "$x"; done
for x in "${SKIPPED[@]:-}";   do [ -n "$x" ] && printf '   – skipped:   %s\n' "$x"; done
for x in "${FAILED[@]:-}";    do [ -n "$x" ] && printf '   \033[31m✗ FAILED:\033[0m    %s\n' "$x"; done

cat <<EOF

>> The KWin effect reloads live (kwin/reload.sh, run above) — only a KWin
   upgrade needs a re-login. The GNOME extension always needs a re-login to
   pick up new code.
   Palette/rule changes from poxicle-config apply live either way.
>> Logs for this run: $LOGDIR
EOF
[ "${NEED_RELOGIN:-0}" = 1 ] && printf '\n\033[33m>> The KWin effect did not reload live (a KWin upgrade?) — log out and back in.\033[0m\n'

[ "${#FAILED[@]}" -eq 0 ]
