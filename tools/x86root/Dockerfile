# The x86-64 libraries Pinguin gives x86 programs that are not Steam's (Java, Minecraft), and the programs its x86
# tests run without Steam's runtime: Debian trixie's, the release Steam's Linux runtime 4 is based on.
# build-x86root.sh copies what these packages put in the library folders, and those programs.
FROM debian:trixie
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        libc6 libgcc-s1 libstdc++6 zlib1g \
        libx11-6 libxext6 libxcursor1 libxrandr2 libxxf86vm1 libxrender1 libxi6 libxtst6 libxfixes3 \
        libxcb1 libxau6 libxdmcp6 libbsd0 libmd0 \
        libasound2t64 libfreetype6 libfontconfig1 libexpat1 libpng16-16t64 libbrotli1 libbz2-1.0 libuuid1 \
        bash coreutils openssl python3.13-minimal vulkan-tools \
    && rm -rf /var/lib/apt/lists/*
COPY stage.sh /stage.sh
