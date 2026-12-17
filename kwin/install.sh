#!/usr/bin/env bash
# Build and install the Poxicle KWin effect + its Configure KCM into the live
# system (prefix /usr, so KWin's plugin scanner finds them). Uses a dedicated
# build-install dir so it doesn't disturb the dev build used by run-nested.sh.
#
# After install, enable it: System Settings -> Desktop Effects -> "Poxicle
# Particles" -> (Configure), or the kwriteconfig6 lines printed at the end.
set -e
cd "$(dirname "$0")"

# Force the Qt6 plugin dir KWin actually scans on Arch (/usr/lib/qt6/plugins).
# Without this, KDE_INSTALL_PLUGINDIR can resolve to lib/qt/plugins, which KWin
# never looks in, so the effect never shows up.
PLUGINDIR=lib/qt6/plugins

# ALWAYS clean-build. The effect bakes the compositor version into its plugin
# factory IID (EffectPluginFactory_iid = "org.kde.kwin.EffectPluginFactory" +
# KWIN_PLUGIN_VERSION_STRING). On a KWin point-release update pacman restores
# config-kwin.h with the package-build mtime, which is OLDER than the cached .o
# from the previous build, so an incremental rebuild skips the recompile and
# reinstalls a plugin whose IID still names the previous KWin — which the updated
# compositor then silently refuses to load. Wiping the build dir forces a fresh
# compile against the current headers every time.
rm -rf build-install
cmake -S . -B build-install -DCMAKE_INSTALL_PREFIX=/usr -DKDE_INSTALL_PLUGINDIR="$PLUGINDIR"
cmake --build build-install

# Fail loudly if the built plugin's IID doesn't match the running KWin, instead
# of installing a plugin the compositor will quietly ignore.
built_so="build-install/bin/kwin/effects/plugins/poxicle.so"
baked_ver=$(strings -a "$built_so" | grep -o 'EffectPluginFactory[0-9][0-9.]*' | head -1 | sed 's/EffectPluginFactory//')
kwin_ver=$(kwin_wayland --version 2>/dev/null | grep -o '[0-9][0-9.]*')
if [ -n "$baked_ver" ] && [ -n "$kwin_ver" ] && [ "$baked_ver" != "$kwin_ver" ]; then
    echo "ERROR: built effect targets KWin $baked_ver but running KWin is $kwin_ver." >&2
    echo "       Refusing to install a plugin the compositor won't load." >&2
    exit 1
fi

echo
echo ">> installing to /usr/$PLUGINDIR (sudo)..."
sudo cmake --install build-install

# Remove copies from the earlier wrong path (pre-fix installs landed here).
sudo rm -f /usr/lib/qt6/plugins/kwin/effects/plugins/poxicle_kwin.so \
           /usr/lib/qt/plugins/kwin/effects/plugins/poxicle_kwin.so \
           /usr/lib/qt/plugins/kwin/effects/configs/kwin_poxicle_config.so 2>/dev/null || true

# Refresh KDE's plugin/service cache so System Settings lists the new effect.
kbuildsycoca6 >/dev/null 2>&1 || true

# Load the new code in the running session (no logout; see reload.sh).
./reload.sh || true

cat <<'EOF'

>> installed:
     /usr/lib/qt6/plugins/kwin/effects/plugins/poxicle.so   (loader KWin loads)
     /usr/lib/poxicle/poxicle-kwin-effect-<stamp>.so        (the effect, + symlink)
     /usr/lib/qt6/plugins/kwin/effects/configs/kwin_poxicle_config.so

>> reload after any reinstall (no logout):  ./reload.sh

>> to remove later: delete the files above (and /usr/lib/poxicle) and disable
   the plugin: kwriteconfig6 --file kwinrc --group Plugins --key poxicleEnabled false
EOF
