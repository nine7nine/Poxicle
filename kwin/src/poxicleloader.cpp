/* poxicleloader.cpp — the KWin plugin KWin actually loads (plugin id "poxicle").
 *
 * WHY THIS EXISTS: KWin never unloads an effect plugin's library, and both Qt's
 * plugin loader and dlopen() hand back the library already in memory for the
 * same path. So with the effect compiled straight into the plugin, D-Bus
 * unloadEffect + loadEffect re-runs the code from login, whatever has been
 * installed since — new effect code needed a logout.
 *
 * So this plugin is a small, stable loader, and the effect itself lives in its
 * own library (poxicleeffect.cpp & co.), installed under a NEW file name on every
 * install with a fixed symlink pointing at the newest (POX_IMPL_LINK). Each
 * createEffect() resolves that link and dlopen()s the real, never-seen-before
 * path, so `qdbus org.kde.KWin /Effects …unloadEffect poxicle` followed by
 * `…loadEffect poxicle` runs freshly installed effect code in the live session.
 *
 * Older effect libraries stay mapped until logout (never dlclose'd — Qt can keep
 * metaobject data from them alive): a few hundred KB per reinstall.
 *
 * A KWin upgrade still needs a re-login: the loader refuses an effect library
 * built for a different KWin than the one running (its effect ABI has no
 * cross-version compatibility), falling back to an effect that draws nothing.
 */
#include <effect/effect.h>
#include <effect/effecthandler.h>

#include <QByteArray>
#include <QtGlobal>

#include <climits>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

namespace {

using CreateFn = KWin::Effect *(*)();
using AbiFn = const char *(*)();

// The effect library for this KWin, or nullptr (with a warning) if there is
// none or it was built for another KWin. POXICLE_KWIN_IMPL overrides the
// installed link (the nested dev sessions point it at the build tree).
KWin::Effect *createFromLibrary()
{
    QByteArray link = qgetenv("POXICLE_KWIN_IMPL");
    if (link.isEmpty())
        link = QByteArrayLiteral(POX_IMPL_LINK);

    char real[PATH_MAX];
    if (!realpath(link.constData(), real)) {
        qWarning("poxicle: no effect library at %s", link.constData());
        return nullptr;
    }
    void *lib = dlopen(real, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        qWarning("poxicle: cannot load %s: %s", real, dlerror());
        return nullptr;
    }
    auto abi = reinterpret_cast<AbiFn>(dlsym(lib, "poxicle_kwin_abi"));
    auto create = reinterpret_cast<CreateFn>(dlsym(lib, "poxicle_kwin_create"));
    if (!abi || !create) {
        qWarning("poxicle: %s is not a poxicle effect library", real);
        return nullptr;
    }
    if (std::strcmp(abi(), KWIN_PLUGIN_VERSION_STRING) != 0) {
        qWarning("poxicle: %s was built for KWin %s but this KWin is %s — log out and back in",
                 real, abi(), KWIN_PLUGIN_VERSION_STRING);
        return nullptr;
    }
    qInfo("poxicle: loaded effect %s", real);
    return create();
}

} // namespace

class KWIN_PLUGIN_FACTORY_NAME : public KWin::EffectPluginFactory
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID EffectPluginFactory_iid FILE "metadata.json")
    Q_INTERFACES(KPluginFactory)

public:
    bool isSupported() const override
    {
        return KWin::effects->isOpenGLCompositing();
    }
    bool enabledByDefault() const override
    {
        return true;
    }
    KWin::Effect *createEffect() const override
    {
        if (KWin::Effect *effect = createFromLibrary())
            return effect;
        return new KWin::Effect();   // loaded, but draws nothing until fixed
    }
};

#include "poxicleloader.moc"
