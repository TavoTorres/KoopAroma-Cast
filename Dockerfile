FROM devkitpro/devkitppc:latest

RUN dkp-pacman -Syu --noconfirm wiiu-dev wiiu-sdl2 wiiu-sdl2_image wiiu-sdl2_ttf ppc-zlib ppc-mbedtls

RUN bash -lc "source /etc/profile.d/devkit-env.sh && \
    git clone --depth 1 https://github.com/GaryOderNichts/FFmpeg-wiiu.git /tmp/FFmpeg-wiiu && \
    cd /tmp/FFmpeg-wiiu && \
    ./configure-wiiu --enable-network --enable-protocol=http,tcp,hls --enable-demuxer=mov,matroska,mpegts,mp3,flac,hls,mjpeg --enable-decoder=h264,h264_wiiu,aac,mp3,flac,mjpeg,mpeg4 && \
    make -j\$(nproc) && make install"

WORKDIR /project
COPY . /project

RUN bash -lc "source /etc/profile.d/devkit-env.sh && \
    cmake -DCMAKE_TOOLCHAIN_FILE=\$DEVKITPRO/cmake/WiiU.cmake -B build && \
    cmake --build build -j\$(nproc)"
