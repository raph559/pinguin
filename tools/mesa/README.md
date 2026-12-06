# Pinguin's Mesa GLX driver

Build the release archive in WSL with Docker, then package the IPA with a fresh build number.

```sh
bash tools/mesa/build-mesa.sh --release
python3 ios/tools/package.py --version 1.0.0 --build 268
```

The packager requires `mesa-pinguin-release.tar` under `MD_NATIVE_CACHE` (default `~/.cache/pinguin-native`) and records the archive's SHA-256 in `Info.plist`. The GLX launch path selects the packaged driver with async present for ARM64 programs and for x86 programs using FEX's OpenGL thunk.

- Use `package.py --stock-mesa` for an IPA that uses the guest's system Mesa.
- Run `bash tools/mesa/build-mesa.sh` to produce the upstream test archive `mesa-pinguin.tar` in the same cache. Pass `package.py --mesa /path/to/mesa-pinguin.tar` to build an IPA with that archive.
- In a release IPA, the benchmark accepts `control` for the system build, `mesa` for the packaged build with synchronous present, and `async` for the same packaged build with async present. `control` selects the system build even when combined with other options.

The distro-source build uses the same upstream tarball as Ubuntu Mesa 26.0.8-1ubuntu0.3. It applies the Ubuntu patch series and upstream's two Zink fixes for sampler-view rebinding and depth/stencil aspects. upstream's Turnip patches affect a driver that this archive does not build.

The archive contains ARM64 GLX, GBM and DRI libraries for Zink and softpipe. It uses GCC 15.2.0 with Meson release optimization (`-O3 -DNDEBUG`, no LTO). The root's `+release1` Mesa comes from the Ubuntu packaging recipe, which uses Debian build flags and disables LTO. The installed root library is stripped, so its exact GCC version cannot be confirmed from that file. It links LLVM 21.1 and includes several other drivers. The isolated archive has no LLVM, EGL, video codecs or Vulkan driver. On iOS, Pinguin's Vulkan loader forwards Vulkan to KosmicKrisp (Mesa's Vulkan-on-Metal 4 driver, built by `tools/kosmickrisp/build-kosmickrisp.sh`).

The GLX launcher prepends `/opt/pinguin/mesa/lib` to the guest library search path and sets `LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri`. It uses the same ARM64 driver for native GLX, FEX with the Debian x86 root, and FEX with the x86 root assembled from Steam's runtime. Vulkan sessions use `/opt/pinguin/vk`, and ANGLE sessions use `/opt/pinguin/gl`. Steam's client currently runs its web UI with GPU acceleration disabled.

Compare `mesa` and `async` to measure the presentation change with the same library build. In the guest, the equivalent is running with `ZINK_PINGUIN_ASYNC_PRESENT=0` and `ZINK_PINGUIN_ASYNC_PRESENT=1`.

When enabled, Kopper keeps one binary semaphore for each swapchain image and passes its wait to Pinguin instead of waiting for a separate fence on the submit thread. Pinguin releases an image for acquisition after its present fence has completed and the presenter has finished using the image. Swapchain destruction drains the queue before destroying its semaphores. The option is for Pinguin's Vulkan WSI only.

## Repeating a comparison

Tap **Bench** to run the default configuration on a fresh copy of Pinguin Port at 1280 × 720. For a comparison, put a UTF-8 file named `BenchPlan.txt` next to `Bench.log` in the app's `Library/Application Support/Pinguin` directory, then tap **Bench**. The app consumes the file once and runs each line on a fresh copy of the map. This pair measures the synchronization change at 60 FPS with the same driver.

```text
mesa+60
default+60
```

Omit `+60` to measure uncapped rendering. A ProMotion device also accepts `+120`. The paced profiles report the Metal presentations that reached the display during each scene. Append `+light`, `+push`, or `+no-fbo` to `default` to test fast-call timing, zink's earlier push descriptors (descriptor pools are the default since build 198), or removal of Minecraft's intermediate framebuffer individually. `+pass-trace` logs the commands around render passes, and `+zs-predict` drops depth stores predicted to be unused every other 10 s window, for measurement only. `eager` uses the system driver and allocates X11 readback buffers at swapchain creation for comparison with `control`.

Each completed run adds one dated entry to `Bench.log`. For process memory comparisons, quit and reopen Pinguin before each run. The operating system's thermal state and the order of the runs are also relevant when comparing frame rates.
