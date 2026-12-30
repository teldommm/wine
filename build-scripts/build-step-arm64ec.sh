#!/bin/bash
# wine-proton-9.0-arm64ec for Android (arm64ec + aarch64 + i386).
#
# Toolchain/termuxfs setup follows the existing proton CI scripts. Configure flags are the ones
# from this tree's build.sh (built --without-xinput --without-xinput2: raw mouse input / WM_INPUT
# is derived from core pointer events in win32u, not from XI2 raw events).

export ARCH="aarch64"
export WIN_ARCH="arm64ec,aarch64,i386"
export OUTPUT_DIR="$HOME/compiled-files-aarch64"
export PACKAGE_NAME="proton-9.0-arm64ec"

export deps="$HOME/termuxfs/aarch64/data/data/com.termux/files/usr"
export RUNTIME_PATH="/data/data/com.termux/files/usr"
export install_dir=$deps/../opt/wine

export TOOLCHAIN="$HOME/Android/Sdk/ndk/27.3.13750724/toolchains/llvm/prebuilt/linux-x86_64/bin"
export LLVM_MINGW_TOOLCHAIN="$HOME/toolchains/llvm-mingw-20250920-ucrt-ubuntu-22.04-x86_64/bin"
export TARGET=aarch64-linux-android28
export PATH=$LLVM_MINGW_TOOLCHAIN:$PATH

# ccache (when installed): wraps the NDK clang and, through the clang symlinks first on PATH,
# the llvm-mingw cross compiler, so CI rebuilds reuse unchanged objects.
if command -v ccache >/dev/null 2>&1; then
  export CCACHE_DIR="${CCACHE_DIR:-$HOME/.ccache}"
  ccache -M 3G >/dev/null 2>&1 || true
  mkdir -p "$HOME/ccache-bin"
  ln -sf "$(command -v ccache)" "$HOME/ccache-bin/clang"
  ln -sf "$(command -v ccache)" "$HOME/ccache-bin/clang++"
  export PATH="$HOME/ccache-bin:$PATH"
  export CC="ccache $TOOLCHAIN/$TARGET-clang"
  export CXX="ccache $TOOLCHAIN/$TARGET-clang++"
else
  export CC=$TOOLCHAIN/$TARGET-clang
  export CXX=$TOOLCHAIN/$TARGET-clang++
fi
export AS=$TOOLCHAIN/$TARGET-clang
export AR=$TOOLCHAIN/llvm-ar
export LD=$TOOLCHAIN/ld
export RANLIB=$TOOLCHAIN/llvm-ranlib
export STRIP=$TOOLCHAIN/llvm-strip
export DLLTOOL=$LLVM_MINGW_TOOLCHAIN/llvm-dlltool

export PKG_CONFIG_LIBDIR=$deps/lib/pkgconfig:$deps/share/pkgconfig
export ACLOCAL_PATH=$deps/lib/aclocal:$deps/share/aclocal
export CPPFLAGS="--sysroot=$TOOLCHAIN/../sysroot -idirafter $deps/include"

# -O2 as configure's default; -g0 instead of -g (no debug info). Setting CFLAGS replaces
# configure's default "-g -O2", so the optimization level must be given here. CROSSCFLAGS is the
# same for the PE side (arm64ec/aarch64/i386 DLLs).
export C_OPTS="-g0 -O2 -Wno-declaration-after-statement -Wno-implicit-function-declaration -Wno-int-conversion"
export CFLAGS=$C_OPTS
export CXXFLAGS=$C_OPTS
export CROSSCFLAGS="-g0 -O2"
export LDFLAGS="-L$deps/lib -Wl,-rpath=$RUNTIME_PATH/lib"

export FREETYPE_CFLAGS="-I$deps/include/freetype2"
export PULSE_CFLAGS="-I$deps/include/pulse"
export PULSE_LIBS="-L$deps/lib/pulseaudio -lpulse"
export SDL2_CFLAGS="-I$deps/include/SDL2"
export SDL2_LIBS="-L$deps/lib -lSDL2"
export X_CFLAGS="-I$deps/include/X11"
export X_LIBS="-landroid-sysvshm"
export GSTREAMER_CFLAGS="-I$deps/include/gstreamer-1.0 -I$deps/include/glib-2.0 -I$deps/lib/glib-2.0/include -I$deps/glib-2.0/include -I$deps/lib/gstreamer-1.0/include"
export GSTREAMER_LIBS="-L$deps/lib -lgstgl-1.0 -lgstapp-1.0 -lgstvideo-1.0 -lgstaudio-1.0 -lglib-2.0 -lgobject-2.0 -lgio-2.0 -lgsttag-1.0 -lgstbase-1.0 -lgstreamer-1.0"
export FFMPEG_CFLAGS="-I$deps/include/libavutil -I$deps/include/libavcodec -I$deps/include/libavformat"
export FFMPEG_LIBS="-L$deps/lib -lavutil -lavcodec -lavformat"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"

for arg in "$@"
do
  if [ "$arg" == "--build-sysvshm" ];
  then
    # winex11 links libandroid-sysvshm (X_LIBS, MIT-SHM); termuxfs does not ship it.
    echo "Building android_sysvshm library..."
    cd "$PROJECT_ROOT/android/android_sysvshm"
    bash ./build-aarch64.sh || exit 1
    mkdir -p "$deps/lib"
    cp build-aarch64/libandroid-sysvshm.so "$deps/lib/"
    echo "Copied libandroid-sysvshm.so to $deps/lib/"
    cd "$PROJECT_ROOT"
  fi

  if [ "$arg" == "--configure" ];
  then
    ./configure \
      --enable-archs=$WIN_ARCH \
      --host=$TARGET \
      --prefix $install_dir \
      --bindir $install_dir/bin \
      --libdir $install_dir/lib \
      --exec-prefix $install_dir \
      --with-mingw=clang \
      --with-wine-tools=./wine-tools \
      --with-pulse \
      --with-ffmpeg \
      --with-gstreamer \
      --with-pthread \
      --without-dbus \
      --with-freetype \
      --enable-wineandroid_drv=no \
      --without-cups \
      --without-v4l2 \
      --enable-nls \
      --disable-tests \
      --without-capi \
      --without-coreaudio \
      --without-gettext \
      --with-gettextpo=no \
      --without-gphoto \
      --without-inotify \
      --without-netapi \
      --without-opencl \
      --without-oss \
      --without-pcap \
      --without-sane \
      --without-udev \
      --without-unwind \
      --without-usb \
      --without-xfixes \
      --without-xcomposite \
      --with-xcursor \
      --without-xinerama \
      --without-xinput \
      --without-xinput2 \
      --without-xrandr \
      --without-xrender \
      --without-xshape \
      --with-xshm \
      --without-xxf86vm \
      --without-wayland \
      --without-pcsclite || exit 1
  fi

  if [ "$arg" == "--build" ]
  then
    echo "Building..."
    rm -rf $OUTPUT_DIR/bin
    rm -rf $OUTPUT_DIR/lib
    rm -rf $OUTPUT_DIR/share
    rm -rf $install_dir
    make -j$(nproc) || exit 1
  fi

  if [ "$arg" == "--install" ]
  then
    echo "Installing..."
    mkdir -p $OUTPUT_DIR/bin
    mkdir -p $OUTPUT_DIR/lib
    mkdir -p $OUTPUT_DIR/share
    mkdir -p $install_dir
    make install -j$(nproc) || exit 1
    cp -r $install_dir/bin/wine* $OUTPUT_DIR/bin
    cp -r $install_dir/bin/reg* $OUTPUT_DIR/bin
    cp -r $install_dir/bin/msi* $OUTPUT_DIR/bin
    cp -r $install_dir/bin/notepad $OUTPUT_DIR/bin
    cp -r $install_dir/lib/wine  $OUTPUT_DIR/lib
    cp -r $install_dir/share/wine  $OUTPUT_DIR/share

    # llvm-strip handles both ELF (unix .so, loaders, wineserver) and PE (DLLs/EXEs); --strip-all
    # keeps the PE export directory and ELF .dynsym, so everything still loads. Non-fatal per file.
    echo "Stripping binaries..."
    before_mb=$(du -sm $OUTPUT_DIR | cut -f1)
    find $OUTPUT_DIR/lib $OUTPUT_DIR/bin -type f \
      \( -name '*.dll' -o -name '*.exe' -o -name '*.drv' -o -name '*.sys' -o -name '*.so' \
         -o -name 'wine' -o -name 'wine-preloader' -o -name 'wineserver' \) \
      -print0 | while IFS= read -r -d '' f; do
        "$STRIP" --strip-all "$f" 2>/dev/null || "$STRIP" --strip-debug "$f" 2>/dev/null || true
      done
    echo "Package tree: ${before_mb}MB -> $(du -sm $OUTPUT_DIR | cut -f1)MB after strip"
  fi

  if [ "$arg" == "--package" ]
  then
    (
      set -eo pipefail
      export LC_ALL=C
      cd "$OUTPUT_DIR"
      for entry in bin/wine bin/wineserver lib/wine share/wine; do
        [[ -e "$entry" ]] || { echo "Missing $OUTPUT_DIR/$entry" >&2; exit 1; }
      done

      # Wine resolves this symbol with dlsym, so it survives stripping.
      driver=lib/wine/aarch64-unix/winex11.so
      if ! grep -aFq 'XcursorImagesLoadCursor' "$driver"; then
        echo "Missing Xcursor support in $driver. Check libXcursor headers and reconfigure." >&2
        exit 1
      fi

      archive="$HOME/$PACKAGE_NAME.tar.zst"
      partial=$(mktemp "$archive.XXXXXX")
      trap 'rm -f -- "$partial"' EXIT

      # Group matching DLL names across architectures within the 128 MiB window.
      # Use a slash after the basename so even tabs and newlines in paths survive.
      find bin lib share -printf '%f/%p\0' |
        sort -z -t / -k1,1 |
        cut -z -d / -f2- |
        tar --format=gnu --no-recursion --hard-dereference --owner=0 --group=0 \
            --numeric-owner --mtime=@0 -cf - --null -T - |
        zstd --ultra -22 --long=27 -T4 -q -c > "$partial"

      zstd -qt "$partial"
      chmod 644 "$partial"
      mv -f -- "$partial" "$archive"
      echo "$PACKAGE_NAME.tar.zst: $(stat -c %s "$archive") bytes"
    )
    status=$?
    if (( status != 0 )); then exit "$status"; fi
  fi
done
