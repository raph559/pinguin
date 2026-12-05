# Linux build machine for KosmicKrisp's precompile tools (mesa_clc, vtn_bindgen2, kk_clc). The iOS library itself is
# cross-compiled outside the container with the iOS SDK's clang (build-kosmickrisp.sh).
FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential pkg-config git ca-certificates python3 python3-mako python3-yaml python3-packaging \
        meson ninja-build bison flex glslang-tools zlib1g-dev libexpat1-dev libdrm-dev \
        llvm-19-dev libclang-19-dev clang-19 libclc-19-dev libllvmspirvlib-19-dev llvm-spirv-19 spirv-tools \
    && rm -rf /var/lib/apt/lists/*
