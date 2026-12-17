#!/usr/bin/env bash
# Reload the Poxicle KWin effect in the RUNNING session — no logout — picking up
# the most recently installed effect code. Works because the plugin KWin loads
# (poxicle.so) is a small loader that opens the newest installed effect library
# afresh on every load; see src/poxicleloader.cpp. ../install.sh runs this.
#
# The only thing that still needs a re-login is a KWin upgrade (the running
# compositor is then older than what the effect was built for).
set -u

fx() { qdbus org.kde.KWin /Effects org.kde.kwin.Effects."$@"; }

if ! fx isEffectLoaded poxicle >/dev/null 2>&1; then
    echo "poxicle: no KWin on this session bus — run this from your desktop session" >&2
    exit 1
fi

# The effect used to be one library under the plugin id "poxicle_kwin"; it is
# "poxicle" now. Enable the new id for future logins, retire the old one.
kwriteconfig6 --file kwinrc --group Plugins --key poxicleEnabled true
kwriteconfig6 --file kwinrc --group Plugins --key poxicle_kwinEnabled --delete

fx unloadEffect poxicle_kwin >/dev/null 2>&1 || true
fx unloadEffect poxicle >/dev/null 2>&1 || true
fx loadEffect poxicle >/dev/null 2>&1 || true

if [ "$(fx isEffectLoaded poxicle 2>/dev/null)" = "true" ]; then
    lib=$(readlink /usr/lib/poxicle/poxicle-kwin-effect.so 2>/dev/null)
    echo "poxicle: reloaded ✓ ${lib:+($lib)}"
else
    echo "poxicle: KWin did not load the effect — see: journalctl --user -b -g poxicle" >&2
    exit 1
fi
