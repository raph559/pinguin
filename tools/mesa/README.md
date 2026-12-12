# Pinguin's Mesa GLX driver

`build-mesa.sh` builds an ARM64 Mesa GLX for the guest root, in Docker (WSL works):

```sh
bash tools/mesa/build-mesa.sh --release
```

It writes `mesa-pinguin-release.tar` to `PINGUIN_NATIVE_CACHE` (default `~/.cache/pinguin`), the archive `ios/tools/package.py` calls `RELEASE_MESA`. Pass it to `guest_root()` to put it at `/opt/pinguin/mesa` in the guest root. `mesa_digest()` checks that it holds ARM64 `zink_dri.so` and `libGLX_mesa.so.0` and returns its SHA-256.

- Pass no archive to `guest_root()` for a root that uses the guest's system Mesa.
- `bash tools/mesa/build-mesa.sh` without `--release` builds the upstream test archive `mesa-pinguin.tar` in the same cache. Pass its path to `guest_root()` to use it instead.

## What's in the archive

Both builds start from the same upstream Mesa 26.0.8 tarball as Ubuntu's Mesa 26.0.8-1ubuntu0.3 and apply `pinguin-async-present.patch`. `--release` also applies Ubuntu's patch series, then every patch in `tools/mesa/patches/`. Two of them, 0004 and 0005, are zink fixes by other authors, for sampler-view rebinding and depth/stencil aspects; each patch names its author. `Mesa-source.txt` in the archive lists the patches applied.

The archive has ARM64 GLX, GBM and DRI libraries for zink and softpipe, built with GCC 15.2.0 and Meson's release optimization (`-O3 -DNDEBUG`, no LTO). It has no LLVM, EGL, video codecs or Vulkan driver. The guest root's own Mesa package, built from Ubuntu's packaging recipe with Debian's build flags, links LLVM 21.1 and includes several other drivers. On iOS, Pinguin's Vulkan loader forwards Vulkan to KosmicKrisp (Mesa's Vulkan-on-Metal 4 driver, built by `tools/kosmickrisp/build-kosmickrisp.sh`).

## How the engine uses it

When the app's `Info.plist` sets `PinguinIncludesMesa`, the engine's GLX sessions use this driver with async present by default (`defaultGLXSettings`), for ARM64 programs and for x86 programs using FEX's OpenGL thunk. The GLX launcher prepends `/opt/pinguin/mesa/lib` to the guest library search path and sets `LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri`. Native GLX, FEX with the Debian x86 root, and FEX with the x86 root assembled from Steam's runtime all use the same ARM64 driver. Vulkan sessions use `/opt/pinguin/vk`, and ANGLE sessions `/opt/pinguin/gl`.

To compare synchronous and async present with the same library build, run the guest with `ZINK_PINGUIN_ASYNC_PRESENT=0` and then `ZINK_PINGUIN_ASYNC_PRESENT=1`.

With async present, Kopper keeps one binary semaphore per swapchain image and passes its wait to Pinguin, instead of waiting for a separate fence on the submit thread. Pinguin releases an image for acquisition once its present fence has completed and the presenter is done with it. Destroying the swapchain drains the queue before its semaphores go. The option only works with Pinguin's Vulkan WSI.

## Testing core vertex bindings

With the release archive unpacked under `$PINGUIN_ROOT/opt/pinguin/mesa`, run the regression on Linux from the repository root.

```sh
(cd tests && python3 -m unittest test_native_vk.VulkanTests.test_core_vertex_offsets_are_not_client_pointers)
```

The test draws with separate position and color buffers. It deletes the color buffer, binds another with the same stride, then detaches and rebinds it. Each draw must produce the expected pixel. Patch 0020 supplies the current color for the two draws with no color buffer. The color attribute stays enabled in the VAO, and compatibility contexts can still use client arrays. The first draw that reads a missing binding logs `Pinguin: using current attributes for unbound core vertex inputs` with the VAO name and Mesa's input mask.
