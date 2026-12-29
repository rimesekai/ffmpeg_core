export PREFIX=`pwd`/clib
export PREFIX2=`cygpath -w $PREFIX`
export "PATH=$PREFIX/bin:$PATH"
export PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig
export "LIB=$LIB;$PREFIX2/lib"
export "INCLUDE=$INCLUDE;$PREFIX2/include"
FFMPEG_TAG="${FFMPEG_TAG:-n7.1.1}"
mkdir -p cbuild && cd cbuild || exit 1
git clone --depth 1 --branch "$FFMPEG_TAG" 'https://github.com/FFmpeg/FFmpeg.git' ffmpeg && cd ffmpeg || exit 1
./configure \
    --enable-gpl \
    --enable-shared \
    --disable-static \
    --enable-version3 \
    --prefix=${PREFIX2//\\//} \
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
    --pkg-config-flags="--env-only" \
    --toolchain=msvc
if [ $? != 0 ]; then
    cat ffbuild/config.log
    exit 1
fi
make -j8 || exit 1
make -j8 install || exit 1
mv -fv $PREFIX/bin/*.lib $PREFIX/lib || exit 1
