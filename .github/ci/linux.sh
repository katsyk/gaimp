#!/bin/sh
# GAIMP Linux CI steps, shared by .github/workflows/build.yml and local runs.
# Mirrors the deps-debian-nonreloc / gimp-debian-nonreloc jobs of .gitlab-ci.yml
# (Debian trixie + babl/GEGL built from git), minus packaging steps.
#
# Usage (inside a debian:trixie container, from the source root):
#   .github/ci/linux.sh deps         # apt-get install build + test dependencies
#   .github/ci/linux.sh babl-gegl    # build babl and GEGL into $GIMP_PREFIX
#   .github/ci/linux.sh build        # meson setup + ninja
#   .github/ci/linux.sh test         # meson test
#   .github/ci/linux.sh check-diff   # fail if the build changed tracked files
#   .github/ci/linux.sh refs         # print the babl/GEGL refs (for cache keys)
#
# All steps can be re-run: existing clones are moved to the requested ref and
# existing build directories are reconfigured.
#
# Environment:
#   GIMP_PREFIX  install prefix for babl/GEGL (default: $PWD/_install)
#   BABL_REF     babl git tag or branch (default below)
#   GEGL_REF     GEGL git tag or branch (default below)
#   BUILD_JOBS   parallel jobs for ninja (default: ninja's own default)

set -eu

: "${GIMP_PREFIX:=$PWD/_install}"
: "${BABL_REF:=BABL_0_1_128}"
: "${GEGL_REF:=GEGL_0_4_72}"
: "${BUILD_DIR:=_build}"

JOBS_ARG=""
if [ -n "${BUILD_JOBS:-}" ]; then
  JOBS_ARG="-j ${BUILD_JOBS}"
fi

setup_env ()
{
  LIB_SUBDIR="lib/$(gcc -print-multiarch 2>/dev/null || true)"
  PKG_CONFIG_PATH="${GIMP_PREFIX}/${LIB_SUBDIR}/pkgconfig:${GIMP_PREFIX}/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  LD_LIBRARY_PATH="${GIMP_PREFIX}/${LIB_SUBDIR}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  GI_TYPELIB_PATH="${GIMP_PREFIX}/${LIB_SUBDIR}/girepository-1.0${GI_TYPELIB_PATH:+:$GI_TYPELIB_PATH}"
  XDG_DATA_DIRS="${GIMP_PREFIX}/share:/usr/share${XDG_DATA_DIRS:+:$XDG_DATA_DIRS}"
  PATH="${GIMP_PREFIX}/bin:$PATH"
  export PKG_CONFIG_PATH LD_LIBRARY_PATH GI_TYPELIB_PATH XDG_DATA_DIRS PATH
}

step_deps ()
{
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -qq -y --no-install-recommends \
    ca-certificates git \
    build-essential \
    appstream \
    bison \
    desktop-file-utils \
    flex \
    gettext \
    gobject-introspection \
    libgtk-3-bin \
    locales \
    meson \
    ninja-build \
    pkg-config \
    xsltproc \
    at-spi2-core \
    glib-networking \
    iso-codes \
    libaa1-dev \
    libappstream-dev \
    libarchive-dev \
    libasound2-dev \
    libbacktrace-dev \
    libbz2-dev \
    libcfitsio-dev \
    libgexiv2-dev \
    gir1.2-gexiv2-0.10 \
    libgirepository1.0-dev \
    libgs-dev \
    libgtk-3-dev \
    libgudev-1.0-dev \
    libheif-dev \
    libjson-glib-dev \
    libjxl-dev \
    liblcms2-dev \
    liblzma-dev \
    libmng-dev \
    libmypaint-dev \
    libopenexr-dev \
    libopenjp2-7-dev \
    libpoppler-glib-dev \
    libraw-dev \
    librsvg2-dev \
    libtiff-dev \
    libwebp-dev \
    libwmf-dev \
    libxmu-dev \
    libxpm-dev \
    mypaint-brushes \
    poppler-data \
    python3 \
    python3-gi \
    python3-gi-cairo \
    shared-mime-info \
    xdg-utils \
    dbus \
    dbus-daemon \
    xauth \
    xvfb
  grep -qxF 'en_US.UTF-8 UTF-8' /etc/locale.gen ||
    echo 'en_US.UTF-8 UTF-8' >> /etc/locale.gen
  locale-gen
}

# meson setup, or reconfigure if the build directory already exists.
meson_setup ()
{
  builddir="$1"
  shift
  if [ -f "${builddir}/build.ninja" ]; then
    meson setup --reconfigure "${builddir}" "$@"
  else
    meson setup "${builddir}" "$@"
  fi
}

build_one ()
{
  name="$1"
  ref="$2"
  src="_deps/${name}"
  if [ ! -d "${src}/.git" ]; then
    git init -q "${src}"
    git -C "${src}" remote add origin "https://gitlab.gnome.org/GNOME/${name}.git"
  fi
  git -C "${src}" fetch -q --depth=1 origin "${ref}"
  git -C "${src}" checkout -q --detach FETCH_HEAD
  meson_setup "${src}/_build" "${src}" \
    -Dprefix="${GIMP_PREFIX}" -Dbuildtype=debugoptimized
  # shellcheck disable=SC2086
  ninja -C "_deps/${name}/_build" ${JOBS_ARG}
  ninja -C "_deps/${name}/_build" install
}

step_babl_gegl ()
{
  setup_env
  mkdir -p _deps
  build_one babl "${BABL_REF}"
  build_one gegl "${GEGL_REF}"
}

step_build ()
{
  setup_env
  # Headless CI: no gi-docgen developer docs, no Vala/JavaScript/Lua
  # bindings. Python plug-ins stay on (they are required and used by tests).
  meson_setup "${BUILD_DIR}" . \
    -Dprefix="${GIMP_PREFIX}" \
    -Dgi-docgen=disabled \
    -Dvala=disabled \
    -Djavascript=disabled \
    -Dlua=false \
    -Dheadless-tests=enabled \
    -Dcheck-update=no
  # shellcheck disable=SC2086
  ninja -C "${BUILD_DIR}" ${JOBS_ARG}
}

step_test ()
{
  setup_env
  # shellcheck disable=SC2086
  meson test -C "${BUILD_DIR}" --print-errorlogs ${BUILD_JOBS:+--num-processes ${BUILD_JOBS}}
}

step_check_diff ()
{
  # The build regenerates PDB wrappers (app/pdb, libgimp) in the source tree.
  # If they changed, a .pdb file was edited without committing its output.
  out="$(git status --porcelain --untracked-files=no)" || exit 1
  if [ -n "${out}" ]; then
    echo "ERROR: the build modified tracked files (regenerate and commit them):"
    echo "${out}"
    git diff --stat
    exit 1
  fi
}

case "${1:-}" in
  deps)       step_deps ;;
  babl-gegl)  step_babl_gegl ;;
  build)      step_build ;;
  test)       step_test ;;
  check-diff) step_check_diff ;;
  refs)       echo "${BABL_REF}-${GEGL_REF}" ;;
  *) echo "usage: $0 deps|babl-gegl|build|test|check-diff|refs" >&2; exit 2 ;;
esac
