#!/usr/bin/env bash
# Builds examples/mobile as an Android app: android/build.sh OUT.apk [arm64-v8a|x86_64 ...]
#   ANDROID_HOME  SDK with platforms/android-35 and build-tools/35.0.0; JAVA_HOME for its tools
#   ANDROID_NDK   NDK r27 or later (API 29: the Grail runtime needs ELF TLS)
#   GRAIL         a grail compiler with the android-* targets, GRAIL_GRAPHICS its graphics directory
#   HARFBUZZ      an unpacked HarfBuzz 15.2 or later source release
set -euo pipefail
out=$(realpath -m "$1"); shift
abis=("$@"); [[ ${#abis[@]} -gt 0 ]] || abis=(arm64-v8a)
root=$(cd "$(dirname "$0")/.." && pwd)
work=$root/target/android; stage=$work/stage
bin=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
glue=$ANDROID_NDK/sources/android/native_app_glue
tools=$ANDROID_HOME/build-tools/35.0.0
rm -rf "$stage" "$work/graphics"; mkdir -p "$stage/lib"
cp -RL "$GRAIL_GRAPHICS" "$work/graphics"
patch -s -d "$work/graphics" -p1 < "$root/gpu/grail_graphics_crossplatform.patch"

for abi in "${abis[@]}"; do
    case $abi in
        arm64-v8a) arch=aarch64 ;;
        x86_64) arch=x86_64 ;;
        *) echo "unsupported ABI $abi" >&2; exit 2 ;;
    esac
    obj=$work/$abi; mkdir -p "$obj" "$stage/lib/$abi"
    cc=("$bin/$arch-linux-android30-clang" -std=gnu11 -O2 -fPIC -fvisibility=hidden -Wall -Wextra)
    if [[ ! -f $obj/hb.o || ! -f $obj/hb-raster-paint.o ]]; then
        "$bin/$arch-linux-android30-clang++" -std=c++17 -O2 -fPIC -fno-exceptions -fno-rtti -I"$HARFBUZZ/src" -c "$HARFBUZZ/src/harfbuzz.cc" -o "$obj/hb.o"
        for part in draw image paint; do
            "$bin/$arch-linux-android30-clang++" -std=c++17 -O2 -fPIC -fno-exceptions -fno-rtti -I"$HARFBUZZ/src" \
                -c "$HARFBUZZ/src/hb-raster-$part.cc" -o "$obj/hb-raster-$part.o"
        done
    fi
    for src in grail_core grail_reflect grail_wire grail_shader_library grail_vk_common grail_vk_probe \
               grail_vulkan grail_d3d12 grail_graph grail_sdl grail_null grail_null_window; do
        "${cc[@]}" -I"$work/graphics/include" -c "$work/graphics/src/$src.c" -o "$obj/gfx_$src.o"
    done
    "${cc[@]}" -I"$root/gpu" -I"$work/graphics/include" -c "$root/gpu/grail_ui_vk.c" -o "$obj/ui_vk.o"
    "${cc[@]}" -Werror -I"$root/wayland" -I"$root/phone" -I"$glue" -c "$root/android/grail_android.c" -o "$obj/platform.o"
    "${cc[@]}" -Werror -I"$root/wayland" -I"$root/phone" -I"$glue" -c "$root/phone/grail_phone.c" -o "$obj/phone.o"
    "${cc[@]}" -w -I"$glue" -c "$glue/android_native_app_glue.c" -o "$obj/glue.o"
    (cd "$root" && "$GRAIL" build --staticlib --release --target "android-$arch" --module-root src --module-root text/src \
        -o "$obj/libapp.a" examples/mobile/main.grl)
    "$bin/$arch-linux-android30-clang++" -shared -static-libstdc++ -Wl,--no-undefined -Wl,-z,max-page-size=16384 \
        -Wl,-soname,libgrailapp.so -u ANativeActivity_onCreate -Wl,--export-dynamic-symbol=ANativeActivity_onCreate -Wl,--export-dynamic-symbol=Java_* \
        "$obj"/{glue,platform,phone,ui_vk,hb,hb-raster-draw,hb-raster-image,hb-raster-paint}.o "$obj"/gfx_*.o "$obj/libapp.a" \
        -landroid -llog -ldl -lm -o "$stage/lib/$abi/libgrailapp.so"
done

"$tools/aapt2" link -o "$work/unaligned.apk" -I "$ANDROID_HOME/platforms/android-35/android.jar" --manifest "$root/android/AndroidManifest.xml"
jar=$ANDROID_HOME/platforms/android-35/android.jar; mkdir -p "$work/classes"
"$JAVA_HOME/bin/javac" --release 11 -cp "$jar" -d "$work/classes" "$root"/android/java/ml/grail/ui/*.java
"$tools/d8" --release --lib "$jar" --min-api 30 --output "$stage" "$work"/classes/ml/grail/ui/*.class
(cd "$stage" && zip -qr "$work/unaligned.apk" classes.dex lib)
"$tools/zipalign" -f -P 16 4 "$work/unaligned.apk" "$out"
key=$work/debug.jks
[[ -f $key ]] || "$JAVA_HOME/bin/keytool" -genkeypair -keystore "$key" -storepass android -alias debug -keyalg RSA \
    -dname CN=debug -validity 10000 2>/dev/null
"$tools/apksigner" sign --ks "$key" --ks-pass pass:android "$out"
