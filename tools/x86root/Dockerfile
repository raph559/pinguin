# The x86-64 libraries Pinguin gives x86 programs that run without Steam's Linux runtime (Java, Minecraft, .NET/Unity
# games), and the programs its x86 tests run: Debian trixie's, the release Steam's Linux runtime 4 is based on.
# build-x86root.sh copies what these packages put in the library folders, and those programs.

# SDL2 from Debian's source, built as SDL's own releases and Steam's runtime are: it opens X11, ALSA, PulseAudio,
# Wayland and KMS with dlopen when a program asks for them. Debian's package links them all, and its libgbm alone
# pulls in Mesa's x86 drivers and LLVM.
FROM debian:trixie AS sdl2
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/debian.sources \
    && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends dpkg-dev cmake ninja-build \
    && DEBIAN_FRONTEND=noninteractive apt-get build-dep -y libsdl2 \
    && mkdir /src && cd /src && apt-get source -q libsdl2 \
    && cmake -S /src/libsdl2-*/ -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/sdl2 \
        -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_TESTS=OFF -DSDL_RPATH=OFF \
    && cmake --build /build && cmake --install /build \
    && cp /src/libsdl2-*/debian/copyright /opt/sdl2/copyright

# libglu1-mesa brings Mesa's x86 drivers into the image; only libGLU is copied, and it reaches FEX's GL thunk.
FROM debian:trixie
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        libc6 libgcc-s1 libstdc++6 zlib1g libicu76 \
        libx11-6 libxext6 libxcursor1 libxrandr2 libxxf86vm1 libxrender1 libxi6 libxtst6 libxfixes3 \
        libxcb1 libxau6 libxdmcp6 libbsd0 libmd0 \
        libasound2t64 libfreetype6 libfontconfig1 libexpat1 libpng16-16t64 libbrotli1 libbz2-1.0 libuuid1 \
        libxkbcommon0 libxkbcommon-x11-0 libxcb-xkb1 libx11-xcb1 libxinerama1 libxss1 \
        libopenal1 libglu1-mesa \
        bash coreutils openssl python3.13-minimal vulkan-tools \
    && rm -rf /var/lib/apt/lists/*
COPY --from=sdl2 /opt/sdl2 /opt/sdl2
COPY stage.sh /stage.sh
