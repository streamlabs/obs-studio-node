#!/usr/bin/env bash
set -euo pipefail

# Builds the upstream Chromium Crashpad pieces needed by obs-studio-node and
# arranges them in the artifact layout expected by obs-studio-server:
#   <out>/include, <out>/lib, <out>/bin
#
# Usage:
#   ci/build-crashpad-linux.sh [workdir] [output-dir]
# Defaults:
#   workdir    = $HOME/crashpad-linux-build
#   output-dir = $HOME/crashpad-linux-install

WORKDIR="$(realpath -m "${1:-$HOME/crashpad-linux-build}")"
OUTDIR="$(realpath -m "${2:-$HOME/crashpad-linux-install}")"
CRASHPAD_REV="50344e322c3f0e077c87607178237b7c9c233154"
MINI_CHROMIUM_REV="97b2155adfa2af55d403454a3da24cf1991ed879"
LSS_REV="9719c1e1e676814c456b55f5f070eabad6709d31"
ZLIB_REV="fef58692c1d7bec94c4ed3d030a45a1832a9615d"
BUILDTOOLS_REV="efa920ce144e4dc1c1841e73179cd7e23b9f0d5e"

need_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    echo "Missing required command: $1" >&2
    exit 1
  fi
}

fetch_rev() {
  local url="$1"
  local rev="$2"
  local dest="$3"

  if [ ! -d "$dest/.git" ]; then
    rm -rf "$dest"
    mkdir -p "$(dirname "$dest")"
    git clone --filter=blob:none --no-checkout "$url" "$dest"
  fi
  git -C "$dest" fetch --depth 1 origin "$rev"
  git -C "$dest" checkout -q FETCH_HEAD
}

copy_headers() {
  local srcdir="$1"
  local destdir="$2"
  shift 2
  local dir
  for dir in "$@"; do
    if [ -d "$srcdir/$dir" ]; then
      (cd "$srcdir" && find "$dir" -type f \( -name '*.h' -o -name '*.hpp' \) -exec cp --parents '{}' "$destdir" \;)
    fi
  done
}

need_cmd git
need_cmd gn
need_cmd ninja
need_cmd python3

mkdir -p "$WORKDIR"
cd "$WORKDIR"

fetch_rev https://chromium.googlesource.com/crashpad/crashpad "$CRASHPAD_REV" crashpad
fetch_rev https://chromium.googlesource.com/chromium/mini_chromium "$MINI_CHROMIUM_REV" crashpad/third_party/mini_chromium/mini_chromium
fetch_rev https://chromium.googlesource.com/linux-syscall-support.git "$LSS_REV" crashpad/third_party/lss/lss
fetch_rev https://chromium.googlesource.com/chromium/src/third_party/zlib "$ZLIB_REV" crashpad/third_party/zlib/zlib
fetch_rev https://chromium.googlesource.com/chromium/src/buildtools.git "$BUILDTOOLS_REV" crashpad/buildtools

cd crashpad

# Crashpad's current GN files emit -std=c++23. Ubuntu 22.04's default Clang 14
# accepts the same language mode only as -std=c++2b, so use a tiny shim when
# the available clang++ cannot parse the final spelling.
SHIM_DIR="$WORKDIR/clang-shim"
if ! printf 'int main() { return 0; }\n' | clang++ -x c++ -std=c++23 - -o /tmp/crashpad-cxx23-check >/dev/null 2>&1; then
  if command -v clang++-15 >/dev/null 2>&1 && printf 'int main() { return 0; }\n' | clang++-15 -x c++ -std=c++2b - -o /tmp/crashpad-cxx23-check >/dev/null 2>&1; then
    mkdir -p "$SHIM_DIR"
    cat >"$SHIM_DIR/clang++" <<'EOF'
#!/usr/bin/python3
import os
import sys
args = ['/usr/bin/clang++-15'] + ['-std=c++2b' if arg == '-std=c++23' else arg for arg in sys.argv[1:]]
os.execv(args[0], args)
EOF
    chmod +x "$SHIM_DIR/clang++"
    export PATH="$SHIM_DIR:$PATH"
  else
    echo "clang++ cannot compile C++23; install a newer Clang (or clang++-15 for the c++2b compatibility shim)" >&2
    exit 1
  fi
fi
rm -f /tmp/crashpad-cxx23-check

gn gen out/Default --args='is_debug=false target_cpu="x64"'
ninja -C out/Default crashpad_handler crashpad_database_util crashpad_http_upload \
  obj/client/libclient.a obj/client/libcommon.a obj/util/libutil.a \
  obj/third_party/mini_chromium/mini_chromium/base/libbase.a

STAGING_DIR="$WORKDIR/artifact-staging"
rm -rf "$STAGING_DIR"
mkdir -p "$STAGING_DIR/lib" "$STAGING_DIR/bin" "$STAGING_DIR/include"
cp out/Default/crashpad_handler out/Default/crashpad_database_util out/Default/crashpad_http_upload "$STAGING_DIR/bin/"
cp out/Default/obj/third_party/mini_chromium/mini_chromium/base/libbase.a \
  out/Default/obj/client/libcommon.a \
  out/Default/obj/client/libclient.a \
  out/Default/obj/util/libutil.a \
  "$STAGING_DIR/lib/"

copy_headers "$PWD" "$STAGING_DIR/include" client util base build compat minidump snapshot third_party
copy_headers "$PWD/third_party/mini_chromium/mini_chromium" "$STAGING_DIR/include/third_party/mini_chromium/mini_chromium" base build

# Treat OUTDIR as a merge destination rather than an exclusive directory. Users
# may point it at an existing toolchain/runtime root; only overwrite the files
# produced by this script and leave unrelated files intact.
mkdir -p "$OUTDIR"
cp -a "$STAGING_DIR/." "$OUTDIR/"

printf 'Crashpad Linux artifact written to %s\n' "$OUTDIR"
printf 'Configure obs-studio-node with: -DOSN_ENABLE_CRASHPAD=ON -DOSN_CRASHPAD_ROOT=%s\n' "$OUTDIR"
