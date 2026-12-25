#!/bin/bash
# build_android_port.sh — собирает APK для pcrecomp Android порта.
#
# Использование (в Docker-контейнере pcrecomp-android):
#   export ANDROID_HOME=/opt/android-sdk
#   export SDL2_SRC=/opt/SDL2-2.32.10
#   bash /src/ports/recipes/build_android_port.sh [OUT_DIR]
#
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$ROOT/build-android-port}"
P="$ROOT/android"

: "${ANDROID_HOME:?Укажите ANDROID_HOME}"
: "${SDL2_SRC:?Укажите SDL2_SRC}"

export PCRECOMP_SRC="$ROOT"
export GAME_SRC="$ROOT/out_game/src"

mkdir -p "$OUT"

# ---------------------------------------------------------------------------
echo "[1/4] Staging SDL2 source → android/app/jni/SDL"
# ---------------------------------------------------------------------------
if [ ! -f "$P/app/jni/SDL/CMakeLists.txt" ]; then
    rm -rf "$P/app/jni/SDL"
    mkdir -p "$P/app/jni/SDL" "$P/app/src/main/java"
    cp -r "$SDL2_SRC"/. "$P/app/jni/SDL/"
    rm -rf "$P/app/jni/SDL/android-project"
    # SDL Java launcher (SDLActivity.java и т.д.)
    cp -r "$SDL2_SRC/android-project/app/src/main/java/." \
          "$P/app/src/main/java/"
    # Launcher icons
    cp -r "$SDL2_SRC"/android-project/app/src/main/res/mipmap-* \
          "$P/app/src/main/res/" 2>/dev/null || true
else
    echo "      (SDL2 already staged, skipping copy)"
fi
python3 -c '
p = "'"$P"'/app/jni/SDL/src/video/android/SDL_androidvulkan.c"
s = open(p).read()
if "handle:0x" not in s:
    s = s.replace(
        "    _this->vulkan_config.loader_handle = SDL_LoadObject(path);",
        "    if (path && SDL_strncmp(path, \"handle:0x\", 9) == 0) {\n        _this->vulkan_config.loader_handle = (void *)(uintptr_t)SDL_strtoull(path + 7, NULL, 16);\n    } else {\n        _this->vulkan_config.loader_handle = SDL_LoadObject(path);\n    }"
    )
    s = s.replace(
        "        SDL_UnloadObject(_this->vulkan_config.loader_handle);",
        "        if (SDL_strncmp(_this->vulkan_config.loader_path, \"handle:\", 7) != 0) {\n            SDL_UnloadObject(_this->vulkan_config.loader_handle);\n        }"
    )
    open(p, "w").write(s)
'
# Android SDK location for Gradle
echo "sdk.dir=$ANDROID_HOME" > "$P/local.properties"

# ---------------------------------------------------------------------------
echo "[2/4] Bootstrap Gradle wrapper (если нужно)"
# ---------------------------------------------------------------------------
# gradle-wrapper.jar нужен для запуска gradlew.
# В Docker-образе cirruslabs/android-sdk есть системный gradle — используем его.
WRAPPER_JAR="$P/gradle/wrapper/gradle-wrapper.jar"
if [ ! -f "$WRAPPER_JAR" ]; then
  echo "  gradle-wrapper.jar не найден, генерирую через 'gradle wrapper'..."
  mkdir -p "$P/gradle/wrapper"
  if command -v gradle >/dev/null 2>&1; then
    # Генерируем wrapper прямо в папке android/
    (cd "$P" && gradle wrapper --gradle-version=8.6 --quiet)
    echo "  Wrapper сгенерирован."
  else
    # Последний вариант — скачать jar напрямую
    echo "  'gradle' не найден в PATH, скачиваю wrapper jar..."
    curl -fsSL \
      "https://raw.githubusercontent.com/gradle/gradle/v8.6.0/gradle/wrapper/gradle-wrapper.jar" \
      -o "$WRAPPER_JAR"
    echo "  Jar скачан."
  fi
fi
chmod +x "$P/gradlew"

BUILD_TYPE="${BUILD_TYPE:-debug}"
if [ "$BUILD_TYPE" = "release" ]; then
    GRADLE_TASK="assembleRelease"
    APK_SRC="$P/app/build/outputs/apk/release/app-release.apk"
    APK_DST="$OUT/pcrecomp-release.apk"
else
    GRADLE_TASK="assembleDebug"
    APK_SRC="$P/app/build/outputs/apk/debug/app-debug.apk"
    APK_DST="$OUT/pcrecomp.apk"
fi

# ---------------------------------------------------------------------------
echo "[3/4] gradle $GRADLE_TASK"
# ---------------------------------------------------------------------------
GRADLE_USER_HOME="$OUT/.gradle" \
  bash "$P/gradlew" -p "$P" "$GRADLE_TASK" --console=plain \
    --no-daemon \
    -Pandroid.ndkVersion=27.2.12479018

# ---------------------------------------------------------------------------
echo "[4/4] Копирую APK"
# ---------------------------------------------------------------------------
cp "$APK_SRC" "$APK_DST"
echo "APK готов: $APK_DST"
ls -lh "$APK_DST"
