#!/bin/sh
set -eu

OPT_PREFIX=$HOME/opt
X11_PREFIX=${OPT_PREFIX}/x11/current

if [ ! -d "${OPT_PREFIX}" ]; then
  echo "ERROR: $HOME/opt directory is missing!"
  exit 1
else
  echo "${OPT_PREFIX} directory: OK"
fi

if [ ! -e "${X11_PREFIX}/lib/libX11.so" ] && [ ! -e "${X11_PREFIX}/lib/libX11.a" ]; then
  echo "x11: missing!!! run scripts/deps-x11.sh"
fi

LOCAL_PKGCONFIG=${HOME}/.local/lib/pkgconfig
if [ ! -d "${LOCAL_PKGCONFIG}" ]; then
  mkdir -p ${LOCAL_PKGCONFIG}
fi

LOCAL_BIN=${HOME}/.local/bin
if [ ! -d "${LOCAL_BIN}" ]; then
  mkdir -p ${LOCAL_BIN}
fi

X11_PKGCONFIG="${X11_PREFIX}/lib/pkgconfig:${X11_PREFIX}/share/pkgconfig"

if [ -n "${PKG_CONFIG_PATH+set}" ]; then
  export PKG_CONFIG_PATH="${X11_PKGCONFIG}:${LOCAL_PKGCONFIG}:${PKG_CONFIG_PATH}"
else
  export PKG_CONFIG_PATH="${X11_PKGCONFIG}:${LOCAL_PKGCONFIG}"
fi

if [ ! -f "${OPT_PREFIX}/boost/current/lib/libboost_atomic.so" ]; then
  echo "boost: missing!!!"
fi
BOOST_VERSION=v1.91.0
BOOST_STRING=boost-1.91.0-1
export BOOST_ROOT=${OPT_PREFIX}/boost/current

if [ -n "${CMAKE_PREFIX_PATH+set}" ]; then
  CMAKE_PREFIX_PATH="${X11_PREFIX}:${OPT_PREFIX}/boost/current:${CMAKE_PREFIX_PATH}"
else
  CMAKE_PREFIX_PATH="${X11_PREFIX}:${OPT_PREFIX}/boost/current"
fi
export CMAKE_PREFIX_PATH

# ---------------------------------------------------------------------------
# liburing (libaio replacement via io_uring) - mirror of deps-x11.sh build flow
# ---------------------------------------------------------------------------
LIBURING_PREFIX=${OPT_PREFIX}/liburing/current
LIBURING_SRC=${OPT_PREFIX}/liburing/src
LIBURING_VERSION=2.15

mkdir -p "${LIBURING_PREFIX}" "${LIBURING_SRC}"

LIBURING_PKGCONFIG="${LIBURING_PREFIX}/lib/pkgconfig:${LIBURING_PREFIX}/share/pkgconfig"

if [ -n "${PKG_CONFIG_PATH+set}" ]; then
  export PKG_CONFIG_PATH="${LIBURING_PKGCONFIG}:${PKG_CONFIG_PATH}"
else
  export PKG_CONFIG_PATH="${LIBURING_PKGCONFIG}"
fi

if [ -n "${CMAKE_PREFIX_PATH+set}" ]; then
  export CMAKE_PREFIX_PATH="${LIBURING_PREFIX}:${CMAKE_PREFIX_PATH}"
else
  export CMAKE_PREFIX_PATH="${LIBURING_PREFIX}"
fi

if [ -e "${LIBURING_PREFIX}/lib/pkgconfig/liburing.pc" ]; then
  echo "liburing: OK"
else
  echo "Compiling liburing ${LIBURING_VERSION} ..."
  rm -rf "${LIBURING_SRC}/liburing-${LIBURING_VERSION}"
  mkdir -p "${LIBURING_SRC}/liburing-${LIBURING_VERSION}"
  git clone --depth 1 https://github.com/axboe/liburing.git "${LIBURING_SRC}/liburing-${LIBURING_VERSION}"
  (
    cd "${LIBURING_SRC}/liburing-${LIBURING_VERSION}"
    meson setup build --prefix="${LIBURING_PREFIX}" --buildtype=release
    meson compile -C build
    meson install -C build
  )

  if [ ! -e "${LIBURING_PREFIX}/lib/pkgconfig/liburing.pc" ]; then
    echo "ERROR: liburing did not install liburing.pc" >&2
    exit 1
  fi
fi

if [ ! -f "subprojects/raygui/src/raygui.h" ] || [ ! -f "subprojects/raygui/meson.build" ]; then
  mkdir -p subprojects/raygui
  meson subprojects download raygui
  set +e
  meson subprojects update --reset raygui
  set -e
  cat <<EOF >subprojects/raygui/meson.build
project('raygui', 'c')
raygui_inc = include_directories('src', is_system: true)
raygui_dep = declare_dependency(
  include_directories: raygui_inc
)
meson.override_dependency('raygui', raygui_dep)
EOF
fi

if [ ! -d ".build" ]; then
  meson setup .build --buildtype=release --prefer-static --default-library=static
fi

export BOOST_ROOT=${OPT_PREFIX}/boost/current

meson compile -C .build
