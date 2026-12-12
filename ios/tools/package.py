"""The iOS parts of Pinguin that an app's packager puts into its bundle.

An app that embeds Pinguin compiles ios/Engine with the engine and calls this file for the rest:
- apple_sdk() and ios_compiler(): the iPhoneOS SDK and a clang that targets it;
- guest_root(app, mesa): NativeRoot.tar and NativeExtras.tar, the Linux root the engine unpacks;
- embed_graphics(app): ANGLE's EGL and GLESv2 (from UTM's release) and the KosmicKrisp Vulkan framework;
- mesa_digest(archive): the SHA-256 of the GLX Mesa overlay (RELEASE_MESA by default).

Runs on Linux (or WSL) with an iOS SDK installed as a Swift SDK and an LLVM that knows it (swiftly's clang), after
tools/host-toolchain.sh has prepared the guest root.

    python3 ios/tools/package.py --check   # compiles ios/Engine and the engine for iOS; writes nothing
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

from native_root import native_extras, native_root

IOS = Path(__file__).resolve().parents[1]
REPO = IOS.parent
BUILD = IOS / "build"
NATIVE_CACHE = Path(os.environ.get("PINGUIN_NATIVE_CACHE", Path.home() / ".cache/pinguin"))
CACHE = NATIVE_CACHE / "downloads"
RELEASE_MESA = NATIVE_CACHE / "mesa-pinguin-release.tar"
# ANGLE's EGL and GLESv2 frameworks are taken from UTM's release: only they are embedded, not UTM or QEMU.
# KosmicKrisp is built from Mesa by tools/kosmickrisp/build-kosmickrisp.sh.
UTM_IPA = ("UTM-JIT.ipa", "https://github.com/utmapp/UTM/releases/download/v5.0.9-2/UTM.ipa",
           "81a01267b5785e10e868e6ad8a471efa66e267fb8f189fd971c6511a48bcc0c5")
# A position-independent CPython for the guest: Ubuntu's python3 is linked at a fixed address iOS keeps unmapped.
PYTHON = ("cpython-3.14.10+20261124-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
          "https://github.com/astral-sh/python-build-standalone/releases/download/20261124/"
          "cpython-3.14.10%2B20261124-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
          "2f5df923b202f9054b665c4b4c6ee3fc08bf1ec46cc640bb68ec52aecc658d30")


def fetch(name, url, sha256):
    target = CACHE / name
    if target.is_file() and hashlib.sha256(target.read_bytes()).hexdigest() == sha256:
        return target
    CACHE.mkdir(parents=True, exist_ok=True)
    partial = target.with_suffix(".part")
    subprocess.run(["curl", "--fail", "--location", "--silent", "--show-error", "--output", partial, url], check=True)
    if hashlib.sha256(partial.read_bytes()).hexdigest() != sha256:
        partial.unlink()
        raise RuntimeError(f"checksum mismatch for {name}")
    partial.replace(target)
    return target


def apple_sdk():
    if override := os.environ.get("IPHONEOS_SDK"):
        return Path(override)
    if platform.system() == "Darwin":
        return Path(subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip())
    candidates = []
    for config in (Path.home() / ".swiftpm/swift-sdks").glob("*/swift-sdk.json"):
        target = json.loads(config.read_text()).get("targetTriples", {}).get("arm64-apple-ios")
        if target:
            candidates.append(config.parent / target["sdkRootPath"])
    if len(candidates) != 1:
        raise RuntimeError("Set IPHONEOS_SDK to the installed iPhoneOS SDK directory.")
    return candidates[0]


def ios_compiler():
    sdk = apple_sdk()
    runtime = []
    if platform.system() == "Darwin":
        compiler = ["xcrun", "--sdk", "iphoneos", "clang"]
    else:
        bundled = next((p / "toolset/bin/ld64.lld" for p in sdk.parents if (p / "toolset/bin/ld64.lld").is_file()), None)
        compiler = ["clang", f"--ld-path={bundled}", "-mlinker-version=1115.7"] if bundled else ["clang", "-fuse-ld=lld"]
        for parent in sdk.parents:
            runtimes = sorted(parent.glob("Toolchains/XcodeDefault.xctoolchain/usr/lib/clang/*/lib/darwin/libclang_rt.ios.a"))
            if runtimes:
                runtime = runtimes[-1:]
                break
    return [*compiler, "-target", "arm64-apple-ios15.0", "-isysroot", sdk, "-Os",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", *runtime]


# What ios/Engine and the engine link against, besides libSystem and the SDK's libarchive, libresolv and zlib.
CHECK_FRAMEWORKS = ["Foundation", "UIKit", "QuartzCore", "CoreGraphics", "Metal", "MetalFX", "GameController",
                    "AVFoundation", "CoreHaptics"]


def check():
    engine = [*sorted((REPO / "core").glob("*.c")), *sorted((REPO / "core").glob("*_darwin.S")),
              REPO / "host/host_darwin.c", REPO / "gl/host_gl.c", REPO / "vk/host_vk.c"]
    shell = [path for ext in ("m", "c") for path in sorted((IOS / "Engine").glob(f"*.{ext}"))]
    compiler = [arg for arg in ios_compiler() if not str(arg).endswith(".a")]  # the runtime is a link input
    with tempfile.TemporaryDirectory(prefix="pinguin-check-") as tmp:
        subprocess.run([*compiler, "-c", "-fobjc-arc", "-Wno-unused-command-line-argument",
                        "-I", IOS / "external/libarchive", "-I", REPO / "include", "-I", REPO / "core",
                        "-I", REPO / "host", "-I", REPO / "gl", "-I", REPO / "vk", "-I", IOS / "Engine",
                        "-Wno-missing-field-initializers", *shell, *engine], cwd=tmp, check=True)
        # Linked as one library against the SDK, so that a symbol nothing defines fails here and not in the app.
        frameworks = [arg for name in CHECK_FRAMEWORKS for arg in ("-framework", name)]
        subprocess.run([*ios_compiler(), "-dynamiclib", "-o", "check.dylib", *sorted(Path(tmp).glob("*.o")),
                        *frameworks, "-larchive", "-lresolv", "-lz"], cwd=tmp, check=True)
    print(f"Compiled and linked {len(shell)} files of ios/Engine and {len(engine)} of the engine for iOS.")


def embed_graphics(app):
    inspect = (["xcrun", "otool", "-L"] if platform.system() == "Darwin"
               else ["llvm-objdump", "--macho", "--dylibs-used"])
    root = "Payload/UTM.app/"
    prefix = root + "Frameworks/"
    todo, copied = ["EGL", "GLESv2", "vulkan_kosmickrisp"], set()
    with zipfile.ZipFile(fetch(*UTM_IPA)) as distribution:
        members = distribution.namelist()
        while todo:
            name = todo.pop()
            if name in copied:
                continue
            copied.add(name)
            folder = name + ".framework/"
            own = NATIVE_CACHE / "kosmickrisp" / folder
            if name == "vulkan_kosmickrisp" and own.is_dir() and not os.environ.get("PINGUIN_UTM_KOSMICKRISP"):
                # Our build of Mesa's KosmicKrisp (tools/kosmickrisp/build-kosmickrisp.sh) instead of UTM's.
                shutil.copytree(own, app / "Frameworks" / folder, dirs_exist_ok=True)
                print(f"KosmicKrisp: own build of Mesa {(own / 'MESA_COMMIT').read_text().strip()[:12]}", flush=True)
                members_used = []
            else:
                members_used = members
            for member in members_used:
                if member.startswith(prefix + folder) and not member.endswith("/"):
                    dest = app / "Frameworks" / member[len(prefix):]
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    with distribution.open(member) as source, dest.open("wb") as out:
                        shutil.copyfileobj(source, out)
            executable = app / "Frameworks" / folder / name
            executable.chmod(0o755)
            loads = subprocess.check_output([*inspect, executable], text=True)
            todo.extend(re.findall(r"@(?:rpath/|loader_path/\.\./|executable_path/Frameworks/)([^/\s]+)\.framework/", loads))
        (app / "Graphics-Licenses.plist").write_bytes(distribution.read(root + "Settings.bundle/License.plist"))
    print(f"Embedded graphics frameworks: {', '.join(sorted(copied))}", flush=True)


def standalone_python():
    """Unpacks the pinned CPython build once, in its own directory, and returns its `python` directory."""
    archive = fetch(*PYTHON)
    target = CACHE / ("python-" + PYTHON[2][:16])
    if not (target / "python/bin/python3.14").is_file():
        shutil.rmtree(target, ignore_errors=True)
        target.mkdir(parents=True)
        with tarfile.open(archive) as tar:
            tar.extractall(target, filter="data")
    return target / "python"


def file_digest(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        while chunk := stream.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def mesa_digest(archive):
    if not archive.is_file():
        raise RuntimeError(f"Mesa archive missing: {archive}. Build it with bash tools/mesa/build-mesa.sh --release, "
                           "or pass no Mesa archive to guest_root() to use the system driver.")
    with tarfile.open(archive) as tar:
        names = {member.name.removeprefix("./"): member for member in tar}
        for library in ("lib/dri/zink_dri.so", "lib/libGLX_mesa.so.0"):
            member = names.get(library)
            if not member or not (member.isfile() or member.issym()):
                raise RuntimeError(f"Mesa archive is missing {library}: {archive}")
            try:
                with tar.extractfile(member) as elf:
                    header = elf.read(20)
            except (KeyError, TypeError) as error:
                raise RuntimeError(f"Mesa archive has an invalid link at {library}: {archive}") from error
            # ELF64 little-endian ET_DYN for AArch64.
            if header[:6] != b"\x7fELF\x02\x01" or header[16:20] != b"\x03\x00\xb7\x00":
                raise RuntimeError(f"Mesa archive does not have an ARM64 shared library at {library}: {archive}")
        if archive == RELEASE_MESA:
            source = names.get("Mesa-source.txt")
            if not source or not source.isfile() or b"Zink patch: " not in tar.extractfile(source).read():
                raise RuntimeError(f"The release Mesa archive needs the distro patches. Rebuild {archive} with "
                                   "bash tools/mesa/build-mesa.sh --release.")
    with archive.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def guest_root(app, mesa_archive=None):
    fex = Path(os.environ.get("PINGUIN_FEX", NATIVE_CACHE / "fex-pinguin-192"))
    subprocess.run([sys.executable, REPO / "tools/fex/verify-build.py", fex], check=True)
    env = NATIVE_CACHE / "env.sh"
    if not env.exists():
        raise RuntimeError("Run tools/host-toolchain.sh first: it prepares the guest root and the cross toolchain.")
    subprocess.run(["bash", "-c", f". {env} && make -s -C {REPO} guests gl vk steam"], check=True)
    root = Path(os.environ.get("PINGUIN_ROOT", NATIVE_CACHE / "root"))
    # The x86-64 programs the app's FEX test runs through the FEX-Emu that Steam installs: one without libraries, and
    # one linked against the C library, which it then loads from Steam's PC runtime.
    x86hello, x86dyn = BUILD / "x86hello", BUILD / "x86dyn"
    subprocess.run(["x86_64-linux-gnu-gcc", "-static-pie", "-fPIE", "-nostdlib", "-ffreestanding",
                    "-fno-stack-protector", "-O1", "-o", x86hello, REPO / "selftest/x86hello.c"], check=True)
    # Position independent: iOS cannot load a program at a fixed low address.
    subprocess.run(["x86_64-linux-gnu-gcc", "-fPIE", "-pie", "-O1", "-pthread", "-o", x86dyn,
                    REPO / "selftest/x86dyn.c"], check=True)
    # Java's launcher, position independent (see java_launcher.c).
    java_launcher = BUILD / "java-launcher"
    subprocess.run(["x86_64-linux-gnu-gcc", "-fPIE", "-pie", "-O1", "-o", java_launcher,
                    REPO / "selftest/java_launcher.c", "-ldl"], check=True)
    x86map32, x86nonpie, launcher, stub = BUILD / "x86map32", BUILD / "x86nonpie", BUILD / "unity-launcher", BUILD / "unity-stub/UnityPlayer.so"
    subprocess.run(["x86_64-linux-gnu-gcc", "-fPIE", "-pie", "-O1", "-o", x86map32, REPO / "selftest/x86map32.c"],
                   check=True)
    subprocess.run(["x86_64-linux-gnu-gcc", "-no-pie", "-Wl,-Ttext-segment=0x400000", "-O2", "-pthread",
                    "-o", x86nonpie, REPO / "selftest/x86nonpie.c"], check=True)
    # Unity's own launcher, position independent, with the same libraries and $ORIGIN runpath (see unity_launcher.c);
    # only libpthread is not listed, being part of libc since glibc 2.34.
    stub.parent.mkdir(exist_ok=True)
    subprocess.run(["x86_64-linux-gnu-gcc", "-shared", "-fPIC", "-Wl,-soname,UnityPlayer.so", "-o", stub,
                    REPO / "selftest/unity_player_stub.c"], check=True)
    subprocess.run(["x86_64-linux-gnu-gcc", "-fPIE", "-pie", "-O1", "-o", launcher, REPO / "selftest/unity_launcher.c",
                    "-L", stub.parent, "-l:UnityPlayer.so", "-Wl,-rpath,$ORIGIN", "-Wl,--no-as-needed", "-lm", "-lgcc_s",
                    "-lpthread"], check=True)
    # The Vulkan check built for x86-64, run through FEX's Vulkan thunk. It links against an empty library standing for
    # libvulkan; FEX puts its own (GuestThunks) in its place when it runs.
    probe_source = (REPO / "selftest/vkprobe.c").read_text()
    stub_source, x86vkprobe = BUILD / "vkstub/vkstub.c", BUILD / "x86vkprobe"
    stub_source.parent.mkdir(exist_ok=True)
    stub_source.write_text("".join(f"void {name}(void) {{}}\n"
                                   for name in sorted(set(re.findall(r"\b(vk[A-Z]\w+)\(", probe_source)))))
    stub = stub_source.with_name("libvulkan.so.1")
    subprocess.run(["x86_64-linux-gnu-gcc", "-shared", "-fPIC", "-fno-builtin", "-Wl,-soname,libvulkan.so.1", "-o", stub,
                    stub_source], check=True)
    subprocess.run(["x86_64-linux-gnu-gcc", "-fPIE", "-pie", "-O1", "-I", NATIVE_CACHE / "khr/usr/include",
                    "-idirafter", "/usr/include", "-o", x86vkprobe, REPO / "selftest/vkprobe.c", stub], check=True)
    # Preloaded into the game, so Mono's code needs no memory below 2 GiB (selftest/no_map32.c).
    no_map32 = BUILD / "no_map32.so"
    subprocess.run(["x86_64-linux-gnu-gcc", "-shared", "-fPIC", "-O2", "-o", no_map32, REPO / "selftest/no_map32.c"],
                   check=True)
    sdl_upload = BUILD / "sdl-upload.so"
    subprocess.run(["x86_64-linux-gnu-gcc", "-shared", "-fPIC", "-O2", "-o", sdl_upload,
                    REPO / "steam/sdl_upload.c", "-ldl", "-pthread"], check=True)
    # Preloaded into x86 programs, so a crash says where (selftest/x86crash.c), and a program that crashes on purpose.
    x86crash, x86nullcall = BUILD / "x86crash.so", BUILD / "x86nullcall"
    subprocess.run(["x86_64-linux-gnu-gcc", "-shared", "-fPIC", "-O2", "-o", x86crash, REPO / "selftest/x86crash.c",
                    "-ldl"], check=True)
    subprocess.run(["x86_64-linux-gnu-gcc", "-fPIE", "-pie", "-O1", "-rdynamic", "-o", x86nullcall,
                    REPO / "selftest/x86nullcall.c"], check=True)
    guests, gl, vk, steam_tools = (REPO / "build/linux" / name for name in ("guest", "gl", "vk", "steam"))
    mesa = NATIVE_CACHE / "x11-debs/mesa-utils-bin/usr/bin"
    mesa_x86 = NATIVE_CACHE / "mesa-utils-x86/usr/bin"
    if not (fex / "usr/share/fex-emu/ThunksDB.json").exists():
        raise RuntimeError("Run tools/fex/build-fex.sh first: it builds the app's FEX and its thunks.")
    x86root = NATIVE_CACHE / "x86root.tar"
    if not x86root.exists():
        raise RuntimeError("Run tools/x86root/build-x86root.sh first: it builds the x86 root Java and the x86 tests run with.")
    with tarfile.open(x86root) as tar:
        if "./opt/tests/bin/vkcube" not in tar.getnames():
            raise RuntimeError(f"{x86root} has no programs for the x86 tests: rebuild it with tools/x86root/build-x86root.sh.")
    bench_world = NATIVE_CACHE / "pinguin-port-v1.tar"
    if not bench_world.exists():
        raise RuntimeError(f"Run python3 tools/bench-world/bench_world.py {bench_world} to build the benchmark map.")
    extras = {"/opt/pinguin/m1-selftest.sh": REPO / "selftest/m1-selftest.sh",
              "/opt/pinguin/segv": guests / "segv", "/opt/pinguin/x18probe": guests / "x18probe",
              "/opt/pinguin/alignfault": guests / "alignfault", "/opt/pinguin/churncost": guests / "churncost",
              "/opt/pinguin/nativejit": guests / "nativejit",
              "/opt/pinguin/gl/libEGL.so.1": gl / "libEGL.so.1", "/opt/pinguin/gl/libGLESv2.so.2": gl / "libGLESv2.so.2",
              "/opt/pinguin/vk/libvulkan.so.1": vk / "libvulkan.so.1", "/opt/pinguin/vk/vkprobe": vk / "vkprobe",
              "/opt/pinguin/vk/vkcube": NATIVE_CACHE / "vulkan-tools/usr/bin/vkcube",
              "/opt/pinguin/es2gears_x11": mesa / "es2gears_x11.aarch64-linux-gnu",
              "/opt/pinguin/es2_info": mesa / "es2_info.aarch64-linux-gnu",
              # OpenGL through Mesa's zink, which draws with the guest libvulkan: ARM64, then PC programs whose
              # libGL is FEX's thunk to that same Mesa.
              "/opt/pinguin/glxinfo": mesa / "glxinfo.aarch64-linux-gnu",
              "/opt/pinguin/glxgears": mesa / "glxgears.aarch64-linux-gnu",
              "/opt/pinguin/gldepth": vk / "gldepth",
              "/opt/pinguin/x86/glxinfo": mesa_x86 / "glxinfo.x86_64-linux-gnu",
              "/opt/pinguin/x86/glxgears": mesa_x86 / "glxgears.x86_64-linux-gnu",
              "/opt/pinguin/x86/thunks-gl.json": b'{"ThunksDB": {"Vulkan": 1, "GL": 1}}\n',
              # Steam's web helper launcher and game launch wrappers (PATH / binfmt / compat-tool redirects).
              "/opt/pinguin/steam-bin/taskset": REPO / "steam/taskset",
              "/opt/pinguin/steam-bin/compat-exec": REPO / "steam/compat-exec",
              "/opt/pinguin/steam-bin/x86-exec": REPO / "steam/x86-exec",
              "/opt/pinguin/steam-bin/renice": steam_tools / "renice",
              "/opt/pinguin/x86hello": x86hello, "/opt/pinguin/x86dyn": x86dyn,
              "/opt/pinguin/x86map32": x86map32, "/opt/pinguin/x86nonpie": x86nonpie,
              "/opt/pinguin/x86vkprobe": x86vkprobe, "/opt/pinguin/unity-launcher": launcher,
              "/opt/pinguin/x86/no_map32.so": no_map32, "/opt/pinguin/x86/crash.so": x86crash,
              "/opt/pinguin/x86/sdl-upload.so": sdl_upload,
              "/opt/pinguin/x86/SDL3-LICENSE.txt": REPO / "steam/SDL3-LICENSE.txt",
              "/opt/pinguin/x86/java-launcher": java_launcher,
              "/opt/pinguin/x86nullcall": x86nullcall,
              # Turns on FEX's Vulkan thunk (FEX_THUNKCONFIG).
              "/opt/pinguin/x86/thunks.json": b'{"ThunksDB": {"Vulkan": 1}}\n',
              "/opt/pinguin/x86/asound.conf": REPO / "selftest/asound.conf",
              # The app's own FEX and FEXServer (tools/fex/build-fex.sh), and their OpenGL and Vulkan thunks below.
              "/opt/pinguin/fex/FEX": fex / "FEX", "/opt/pinguin/fex/FEXServer": fex / "FEXServer",
              "/etc/machine-id": b"5049474e55494e00000000000000a64a\n",
              # The root's own was empty, so programs could not resolve localhost or the machine's name (uname's,
              # core/sys_misc.c): Java's logger reported "Could not determine local host name" once Minecraft no
              # longer ran with Steam's runtime, whose name service module had answered for it.
              "/etc/hosts": b"127.0.0.1\tlocalhost\n127.0.1.1\tpinguin\n::1\tlocalhost ip6-localhost ip6-loopback\n"}
    for path in sorted((fex / "usr").rglob("*")):
        if path.is_file():
            extras["/opt/pinguin/fex/" + path.relative_to(fex).as_posix()] = path
    native_root(root, app / "NativeRoot.tar", python=standalone_python())
    # Pinguin's x86 root (tools/x86root): the libraries of the x86 programs that are not Steam's, such as Java, and the
    # programs the x86 tests run before Steam's runtime is installed. And the Bench button's Minecraft world
    # (tools/bench-world), the same on every device.
    trees = {"/opt/pinguin/x86root": x86root, "/opt/pinguin/bench-world": bench_world}
    if mesa_archive:
        trees["/opt/pinguin/mesa"] = mesa_archive
    native_extras(extras, app / "NativeExtras.tar", trees=trees)
    # What the engine compares with what it unpacked last: it unpacks the root again only when NativeRoot.tar changed,
    # and only NativeExtras.tar when that alone did.
    (app / "NativeRoot.digest").write_text(f"root {file_digest(app / 'NativeRoot.tar')}\n"
                                           f"extras {file_digest(app / 'NativeExtras.tar')}\n")
    shutil.copyfile(NATIVE_CACHE / "vulkan-tools/usr/share/doc/vulkan-tools/copyright", app / "vkcube-copyright")
    shutil.copyfile(NATIVE_CACHE / "mesa-utils-x86/usr/share/doc/mesa-utils-bin/copyright", app / "mesa-utils-copyright")
    # The Pinguin commit the app is built with, which the engine's logs name after the app's own version.
    described = subprocess.run(["git", "-C", REPO, "describe", "--tags", "--always", "--dirty"], capture_output=True,
                               text=True)
    (app / "Pinguin.version").write_text((described.stdout.strip() if described.returncode == 0 else "unknown") + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="compile ios/Engine and the engine for iOS")
    if parser.parse_args().check:
        check()
    else:
        parser.print_help()
