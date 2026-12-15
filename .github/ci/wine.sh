#!/bin/bash
set -euo pipefail

mkdir build
cd build
export CFLAGS='-O1 -g0' CROSSCFLAGS='-O1 -g0'
options=(--disable-tests --with-mingw=clang --with-freetype)
if [[ $(uname -s) == Darwin ]]; then
    export CC=/usr/bin/clang CXX=/usr/bin/clang++
    export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
    options+=(--without-x)
    jobs=$(sysctl -n hw.activecpu)
    driver=winemac.drv
else
    options+=(--with-x)
    jobs=$(nproc)
    driver=winex11.drv
fi

if [[ $(uname -m) == arm64 ]]; then
    # Native ARM64 Wine requires restricted entitlements to start on macOS.
    options+=(--enable-archs=aarch64)
    targets=(dlls/{imm32,user32,comctl32_v6,riched20,msftedit,gdi32,dxgi}/all)
else
    options+=(--enable-archs=x86_64)
    targets=(all)
    if [[ $driver == winemac.drv && $SOURCE == candidate ]]; then
        "$CC" -Wall -Werror -Wno-deprecated-declarations -dynamiclib -framework CoreVideo \
            ../wine/.github/ci/probe.c -o gate.dylib
    fi
fi

../wine/configure "${options[@]}" > configure.log 2>&1 || { tail -80 configure.log; exit 1; }
if [[ $(uname -m) == arm64 ]]; then
    if [[ $IMAGE == xcode-27 ]]; then
        targets+=(dlls/{winemac.drv,win32u,wined3d}/all)
        native=dlls/winemac.drv/winemac.so
    else
        # The ARM64 ntdll loader needs posix_spawnattr_set_4k_page_size_np
        # from macOS 27. Compile the Unix objects but don't link against it.
        targets+=(dlls/winemac.drv/aarch64-windows/winemac.drv
                  dlls/win32u/aarch64-windows/win32u.dll
                  dlls/wined3d/aarch64-windows/wined3d.dll)
        objects=$(awk -F: '/^dlls\/(winemac\.drv|win32u|wined3d)\/[^\/ :]+\.o:/ && !seen[$1]++ {print $1}' Makefile)
        while read -r obj; do targets+=("$obj"); done <<< "$objects"
        native=dlls/winemac.drv/cocoa_window.o
    fi
fi
make -s -j"$jobs" "${targets[@]}" > build.log 2>&1 || { tail -100 build.log; exit 1; }
if [[ $(uname -m) == arm64 ]]; then
    # file(1) can succeed even when an input is missing.
    lipo "$native" -verify_arch arm64
    llvm-readobj --file-headers dlls/imm32/aarch64-windows/imm32.dll | grep 'Machine: IMAGE_FILE_MACHINE_ARM64 '
    file "$native" dlls/imm32/aarch64-windows/imm32.dll
    exit 0
fi
if [[ $driver == winex11.drv && $SOURCE == candidate ]]; then
    grep -E '^#define (SONAME_LIBXCB_PRESENT|HAVE_XRRGETPROVIDERRESOURCES) ' include/config.h
    grep -q '^#define SONAME_LIBXCB_PRESENT ' include/config.h
    grep -q '^#define HAVE_XRRGETPROVIDERRESOURCES ' include/config.h
fi

if [[ $driver == winemac.drv ]]; then
    # Wine loads FreeType by soname. Newer dyld versions don't search /usr/local/lib.
    freetype=$(pkg-config --variable=libdir freetype2)
    export DYLD_LIBRARY_PATH="$freetype${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
    # The hosted Mac has a display but no usable OpenGL pixel format.
    # DXGI output enumeration and vblank don't need a 3D device.
    export WINE_D3D_CONFIG=renderer=gdi
fi

export WINEPREFIX="$RUNNER_TEMP/wine-$SOURCE" WINEDEBUG=err+all
export WINEDLLOVERRIDES='mscoree,mshtml,winemenubuilder.exe=d'
trap './server/wineserver -k || :' EXIT
./wine wineboot.exe -i > wineboot.log 2>&1 || { tail -60 wineboot.log; exit 1; }
WINEDEBUG=err+all,trace+vblank ./wine ../probe.exe "$SOURCE" "$driver" 2>&1 | tee probe.log
if [[ $SOURCE == candidate ]]; then
    # One direct KMT request and five DXGI requests must each observe an event.
    if [[ $driver == winemac.drv ]]; then
        event='reached host time'
    else
        event='reached MSC'
    fi
    count=$(grep -c "trace:vblank:.*$event" probe.log || :)
    echo "$count display events ($event)"
    [[ $count -ge 6 ]]
    if [[ $driver == winemac.drv ]]; then
        # Use a fresh process so the ordinary sequential callback checks are unchanged.
        VBLANK_READY="$PWD/vblank-ready" VBLANK_STOPPED="$PWD/vblank-stopped" \
            VBLANK_RELEASE="$PWD/vblank-release" DYLD_INSERT_LIBRARIES="$PWD/gate.dylib" \
            WINEDEBUG=err+all,trace+vblank ./wine ../probe.exe terminate "$driver" 2>&1 | tee terminate.log
        [[ $(grep -c 'winemac display link registration' terminate.log) == 2 ]]
        [[ $(grep -c "trace:vblank:macdrv_WaitForVerticalBlank Display .* $event " terminate.log) == 1 ]]
        VBLANK_RELEASE="$PWD/vblank-release" DYLD_INSERT_LIBRARIES="$PWD/gate.dylib" \
            WINEDEBUG=err+all,trace+vblank ./wine ../probe.exe overlap "$driver" 2>&1 | tee overlap.log
        [[ $(grep -c 'winemac display link registration' overlap.log) == 1 ]]
        [[ $(grep -c "trace:vblank:macdrv_WaitForVerticalBlank Display .* $event " overlap.log) == 1 ]]
    fi
fi
if grep -F 'Wine cannot find the FreeType font library' wineboot.log probe.log; then
    exit 1
fi
