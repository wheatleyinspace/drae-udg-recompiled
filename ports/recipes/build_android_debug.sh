#!/bin/bash
# build_android_debug.sh — то же самое что build_android_port.sh, но с --stacktrace
# Используй когда нужно увидеть полный стектрейс ошибки Gradle.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$ROOT/build-android-port}"
P="$ROOT/android"

: "${ANDROID_HOME:?}"
: "${SDL2_SRC:?}"

export PCRECOMP_SRC="$ROOT"
export GAME_SRC="$ROOT/out_game/src"
mkdir -p "$OUT"

echo "[1/4] Staging SDL2..."
rm -rf "$P/app/jni/SDL"
mkdir -p "$P/app/jni/SDL" "$P/app/src/main/java"
cp -r "$SDL2_SRC"/. "$P/app/jni/SDL/"
rm -rf "$P/app/jni/SDL/android-project"
cp -r "$SDL2_SRC/android-project/app/src/main/java/." "$P/app/src/main/java/"
cp -r "$SDL2_SRC"/android-project/app/src/main/res/mipmap-* "$P/app/src/main/res/" 2>/dev/null || true
echo "sdk.dir=$ANDROID_HOME" > "$P/local.properties"

echo "[2/4] Bootstrap wrapper..."
WRAPPER_JAR="$P/gradle/wrapper/gradle-wrapper.jar"
if [ ! -f "$WRAPPER_JAR" ]; then
  mkdir -p "$P/gradle/wrapper"
  if command -v gradle >/dev/null 2>&1; then
    echo "  Generating via 'gradle wrapper'..."
    (cd "$P" && gradle wrapper --gradle-version=8.6 --quiet)
  else
    echo "  Downloading wrapper jar..."
    curl -fsSL \
      "https://raw.githubusercontent.com/gradle/gradle/v8.6.0/gradle/wrapper/gradle-wrapper.jar" \
      -o "$WRAPPER_JAR"
  fi
fi
chmod +x "$P/gradlew"

echo "[3/4] gradle assembleDebug --stacktrace --info"
GRADLE_USER_HOME="$OUT/.gradle" \
  bash "$P/gradlew" -p "$P" assembleDebug \
    --stacktrace \
    --no-daemon \
    -Pandroid.ndkVersion=27.2.12479018 \
    2>&1 | tee "$OUT/gradle-debug.log"

echo "Лог сохранён: $OUT/gradle-debug.log"
