#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
: "${DEVKITARM:?Set DEVKITARM to the devkitARM installation directory}"
work="$PWD/build/ffmpeg"
archive="$work/ffmpeg-7.1.3.tar.xz"
mkdir -p "$work"
if [[ ! -f "$archive" ]]; then
	curl --fail --silent --show-error --location https://ffmpeg.org/releases/ffmpeg-7.1.3.tar.xz -o "$archive.part"
	mv "$archive.part" "$archive"
fi
echo "f0bf043299db9e3caacb435a712fc541fbb07df613c4b893e8b77e67baf3adbe  $archive" | sha256sum -c
tar -xf "$archive" -C "$work"
cd "$work/ffmpeg-7.1.3"
# On devkitARM, newlib uses long for some 32-bit types that FFmpeg also
# accesses as int. Both are 32-bit here, and strict aliasing must be disabled.
./configure --prefix="$work/install" --target-os=none --arch=arm --cpu=armv6k \
	--enable-cross-compile --cross-prefix="$DEVKITARM/bin/arm-none-eabi-" \
	--extra-cflags='-mfloat-abi=hard -mtp=soft -ffunction-sections -fdata-sections -fno-strict-aliasing -Wno-error=incompatible-pointer-types' \
	--extra-ldflags='-mfloat-abi=hard -specs=nosys.specs' \
	--disable-asm --disable-pthreads --disable-network --disable-autodetect \
	--disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-postproc \
	--disable-everything \
	--enable-demuxer=mov,matroska,mp3,wav,ogg,flac,aac \
	--enable-decoder=h264,mpeg4,vp8,vp9,aac,mp3float,opus,vorbis,flac,pcm_s16le,pcm_u8 \
	--enable-parser=h264,mpeg4video,vp8,vp9,aac,mpegaudio,opus,vorbis,flac
make -j"${JOBS:-4}"
make install
