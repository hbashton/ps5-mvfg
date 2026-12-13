#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build only the CSpot/Bell playback and networking dependencies used by GTA6-FM.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SDK="${SDK:-${PS5_PAYLOAD_SDK:-}}"
[[ -n "$SDK" ]] || { echo "Set SDK or PS5_PAYLOAD_SDK to the PS5 Payload SDK" >&2; exit 2; }
CC="${CC:-$SDK/bin/prospero-clang}"
CXX="${CXX:-$SDK/bin/prospero-clang++}"
AR="${AR:-llvm-ar}"
VENDOR="$ROOT/third_party/cspot"
CSPOT="$VENDOR/cspot"
BELL="$CSPOT/bell"
GEN="$VENDOR/generated"
OUT="$ROOT/build/spotify"
DEPS="$ROOT/.deps/spotify"
mkdir -p "$OUT" "$DEPS"

MBEDTLS_VERSION=3.6.4
MBEDTLS_SHA=ec35b18a6c593cf98c3e30db8b98ff93e8940a8c4e690e66b41dfc011d678110
MBEDTLS_TAR="$DEPS/mbedtls-$MBEDTLS_VERSION.tar.bz2"
MBEDTLS="$DEPS/mbedtls-$MBEDTLS_VERSION"
if [[ ! -f "$MBEDTLS_TAR" ]]; then
    curl -fsSL -o "$MBEDTLS_TAR" \
        "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBEDTLS_VERSION/mbedtls-$MBEDTLS_VERSION.tar.bz2"
fi
echo "$MBEDTLS_SHA  $MBEDTLS_TAR" | sha256sum --check --quiet
[[ -d "$MBEDTLS" ]] || tar -xjf "$MBEDTLS_TAR" -C "$DEPS"

COMMON=(-target x86_64-sie-ps5 -O2 -ffunction-sections -fdata-sections -DBELL_TASK_MIN_STACK=1048576
    -DCSPOT_CDN_CHUNK_SIZE=262144 -DBELL_DISABLE_FMT -DBELL_DISABLE_REGEX
    -DPB_ENABLE_MALLOC -DPB_FIELD_32BIT
    "-DMBEDTLS_USER_CONFIG_FILE=\"$ROOT/src/player/spotify/mbedtls_ps5_config.h\"")
INCLUDES=(-I"$MBEDTLS/include" -I"$BELL/main/io/include" -I"$BELL/main/utilities/include"
    -I"$BELL/main/platform" -I"$BELL/external/nanopb" -I"$BELL/external/nlohmann_json/include"
    -I"$CSPOT/include" -I"$GEN" -I"$BELL/external/tremor"
    -I"$BELL/external/civetweb/include" -I"$ROOT/third_party/spot5-home"
    -I"$ROOT/src/player")

compile() {
    local compiler="$1" flags="$2" outdir="$3"
    shift 3
    rm -rf "$outdir"
    mkdir -p "$outdir"
    local index=0
    for source in "$@"; do
        index=$((index + 1))
        local object="$outdir/$index-$(basename "$source").o"
        # shellcheck disable=SC2086
        "$compiler" $flags "${COMMON[@]}" "${INCLUDES[@]}" -c "$source" -o "$object"
    done
}

MBEDTLS_FLAGS='-std=c11 -w -D__unix__'
compile "$CC" "$MBEDTLS_FLAGS" "$OUT/mbedtls" "$MBEDTLS"/library/*.c
rm -f "$OUT/libmbedtls.a"
"$AR" rcs "$OUT/libmbedtls.a" "$OUT"/mbedtls/*.o

BELL_CPP=(
    "$BELL/main/io/TLSSocket.cpp" "$BELL/main/io/SocketStream.cpp"
    "$BELL/main/io/URLParser.cpp" "$BELL/main/io/HTTPClient.cpp"
    "$BELL/main/io/X509Bundle.cpp" "$BELL/main/utilities/BellLogger.cpp"
    "$BELL/main/utilities/BellUtils.cpp" "$BELL/main/utilities/Crypto.cpp"
    "$BELL/main/utilities/NanoPBHelper.cpp" "$BELL/main/utilities/NanoPBExtensions.cpp"
    "$BELL/main/platform/linux/WrappedSemaphore.cpp"
)
CSPOT_CPP=()
for name in AccessKeyFetcher ApResolve AuthChallenges LoginBlob MercurySession PlainConnection \
    Session ShannonConnection Shannon TimeProvider Utils TrackQueue TrackReference CDNAudioFile \
    PlaybackState SpircHandler TrackPlayer; do
    CSPOT_CPP+=("$CSPOT/src/$name.cpp")
done
compile "$CXX" '-std=c++17 -w -fexceptions -frtti' "$OUT/cpp" "${BELL_CPP[@]}" "${CSPOT_CPP[@]}"

C_SOURCES=("$BELL/main/io/picohttpparser.c" "$BELL/main/utilities/aes.c"
    "$BELL/external/civetweb/civetweb.c"
    "$BELL/external/nanopb/pb_common.c" "$BELL/external/nanopb/pb_decode.c"
    "$BELL/external/nanopb/pb_encode.c" "$ROOT/src/player/spotify/entropy_ps5.c")
while IFS= read -r source; do C_SOURCES+=("$source"); done < <(find "$GEN/protobuf" -maxdepth 1 -name '*.pb.c' -print | sort)
while IFS= read -r source; do
    [[ "$(basename "$source")" == ivorbisfile_example.c ]] || C_SOURCES+=("$source")
done < <(find "$BELL/external/tremor" -maxdepth 1 -name '*.c' -print | sort)
compile "$CC" '-std=c11 -w' "$OUT/c" "${C_SOURCES[@]}"
rm -f "$OUT/libcspot.a"
"$AR" rcs "$OUT/libcspot.a" "$OUT"/cpp/*.o "$OUT"/c/*.o
echo "Spotify dependencies ready: $OUT/libcspot.a $OUT/libmbedtls.a"
