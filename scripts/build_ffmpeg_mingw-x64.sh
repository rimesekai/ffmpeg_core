export PREFIX=`pwd`/clib
FFMPEG_TAG="${FFMPEG_TAG:-n7.1.1}"
mkdir -p cbuild && cd cbuild || exit 1
git clone --depth 1 --branch "$FFMPEG_TAG" 'https://github.com/FFmpeg/FFmpeg.git' ffmpeg && cd ffmpeg || exit 1
./configure \
    --enable-gpl \
    --enable-shared \
    --disable-static \
    --enable-version3 \
    --prefix=$PREFIX \
    --disable-doc \
    --disable-autodetect \
    --disable-encoders \
    --disable-filters \
    "--enable-filter=volume,atempo,equalizer,aresample,aecho" \
    --disable-muxers \
    --enable-bzlib \
    --enable-gnutls \
    --enable-libcdio \
    --enable-zlib \
    || exit 1
make -j8 || exit 1
make -j8 install || exit 1
