# Install the effect library under a never-before-used file name and point the
# fixed symlink the loader resolves (POX_IMPL_DIR/poxicle-kwin-effect.so) at it.
# A running KWin keeps every effect library it has loaded mapped, keyed by path,
# so a fresh path is what lets `unloadEffect` + `loadEffect poxicle` run the new
# code. Files are only ever renamed into place (new inode) — never rewritten — so
# a library KWin has mapped is never modified underneath it. Older copies are
# removed; one KWin still has loaded stays mapped until logout.
#
# Expects POX_EFFECT_FILE (the built library) and POX_IMPL_DIR (set by an
# install(CODE) step just before this script runs).

set(_dir "$ENV{DESTDIR}${POX_IMPL_DIR}")
file(MAKE_DIRECTORY "${_dir}")
file(GLOB _old "${_dir}/poxicle-kwin-effect-*.so")

string(TIMESTAMP _stamp "%Y%m%d%H%M%S%f")   # microseconds: a name is never reused
set(_name "poxicle-kwin-effect-${_stamp}.so")
set(_n 0)
while(EXISTS "${_dir}/${_name}")
    math(EXPR _n "${_n} + 1")
    set(_name "poxicle-kwin-effect-${_stamp}-${_n}.so")
endwhile()

file(COPY_FILE "${POX_EFFECT_FILE}" "${_dir}/${_name}.tmp")
file(CHMOD "${_dir}/${_name}.tmp" PERMISSIONS
     OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
file(RENAME "${_dir}/${_name}.tmp" "${_dir}/${_name}")
file(REMOVE "${_dir}/poxicle-kwin-effect.so.tmp")
file(CREATE_LINK "${_name}" "${_dir}/poxicle-kwin-effect.so.tmp" SYMBOLIC)
file(RENAME "${_dir}/poxicle-kwin-effect.so.tmp" "${_dir}/poxicle-kwin-effect.so")
message(STATUS "Installing: ${_dir}/${_name}")

foreach(_f IN LISTS _old)
    file(REMOVE "${_f}")
endforeach()
