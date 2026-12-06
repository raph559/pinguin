# Pinguin's Mesa GLX driver

Build the release archive in WSL with Docker. The app's packager then puts it in the guest root through `ios/tools/package.py`.

```sh
bash tools/mesa/build-mesa.sh --release
```

`package.py` takes `mesa-pinguin-release.tar` from `MD_NATIVE_CACHE` (default `~/.cache/pinguin-native`; `RELEASE_MESA`), and `mesa_digest()` gives the archive's SHA-256 for the app's `Info.plist`. The GLX launch path selects the packaged driver with async present for ARM64 programs and for x86 programs using FEX's OpenGL thunk.

- Pass no archive to `guest_root()` for a root that uses the guest's system Mesa.
- Run `bash tools/mesa/build-mesa.sh` to produce the upstream test archive `mesa-pinguin.tar` in the same cache, and pass its path to `guest_root()` to use it instead.

The distro-source build uses the same upstream tarball as Ubuntu Mesa 26.0.8-1ubuntu0.3. It applies the Ubuntu patch series and upstream's two Zink fixes for sampler-view rebinding and depth/stencil aspects. upstream's Turnip patches affect a driver that this archive does not build.

The archive contains ARM64 GLX, GBM and DRI libraries for Zink and softpipe. It uses GCC 15.2.0 with Meson release optimization (`-O3 -DNDEBUG`, no LTO). The root's `+release1` Mesa comes from the Ubuntu packaging recipe, which uses Debian build flags and disables LTO. The installed root library is stripped, so its exact GCC version cannot be confirmed from that file. It links LLVM 21.1 and includes several other drivers. The isolated archive has no LLVM, EGL, video codecs or Vulkan driver. On iOS, Pinguin's Vulkan loader forwards Vulkan to KosmicKrisp (Mesa's Vulkan-on-Metal 4 driver, built by `tools/kosmickrisp/build-kosmickrisp.sh`).

The GLX launcher prepends `/opt/pinguin/mesa/lib` to the guest library search path and sets `LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri`. It uses the same ARM64 driver for native GLX, FEX with the Debian x86 root, and FEX with the x86 root assembled from Steam's runtime. Vulkan sessions use `/opt/pinguin/vk`, and ANGLE sessions use `/opt/pinguin/gl`. Steam's client currently runs its web UI with GPU acceleration disabled.

To compare synchronous and async present with the same library build, run the guest with `ZINK_PINGUIN_ASYNC_PRESENT=0` and then `ZINK_PINGUIN_ASYNC_PRESENT=1`.

When enabled, Kopper keeps one binary semaphore for each swapchain image and passes its wait to Pinguin instead of waiting for a separate fence on the submit thread. Pinguin releases an image for acquisition after its present fence has completed and the presenter has finished using the image. Swapchain destruction drains the queue before destroying its semaphores. The option is for Pinguin's Vulkan WSI only.

## Benchmarks

The benchmark that compared these builds on the phone (`BenchPlan.txt`, `Bench.log`) was part of Pinguin's test app, which was removed after build 269. Its code is `ios/App/Bench.m` at commit e9611e1.
