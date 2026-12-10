"""Tries a built Pinguin IPA on the phone: installs it over the copy in LiveContainer, starts it with JIT, has it run
a test as it opens, waits for the result and saves the log.

Known limit: starting it fails right after an install, because LiveContainer only patches and signs a changed app
when you tap it in its own list. The script then asks you to tap Pinguin. Starting it from here has not worked yet.

    uvx --from pymobiledevice3 python ios/tools/device.py --host PHONE_ADDRESS [--test fextest|selftest|vktest|vkcube|x86cube|opengl|godot]

The phone must be paired with this PC, unlocked, reachable over Wi-Fi (PINGUIN_PHONE can hold its address) and in
developer mode with its developer image mounted (StikDebug needs both too). Pinguin must already be installed in
LiveContainer once. Installing and starting it close LiveContainer and whatever runs in it.
"""

import argparse
import asyncio
import json
import os
import plistlib
import posixpath
import sys
import tempfile
import time
import zipfile
import zlib
from pathlib import Path

from pymobiledevice3.lockdown import create_using_mobdev2
from pymobiledevice3.remote.core_device.app_service import AppServiceService
from pymobiledevice3.remote.tunnel_service import CoreDeviceTunnelProxy
from pymobiledevice3.remote.userspace_tunnel import TunnelProvider, UserspaceRsdTunnel
from pymobiledevice3.services.house_arrest import HouseArrestService
from pymobiledevice3.services.installation_proxy import InstallationProxyService

BUILD = Path(__file__).resolve().parents[1] / "build"
APP_FOLDER = "io.github.raph559.pinguin.app"
APP = "/Documents/Applications/" + APP_FOLDER
# Files LiveContainer keeps in the app beside the IPA's own.
LIVECONTAINER_FILES = {"LCAppInfo.plist", "LCAppIconLight.png"}
# The built-in Linux system is most of the app and rarely changes: what was copied is remembered here, and the copy
# kept while it still matches. LiveContainer never rewrites it, unlike the binaries it signs.
KEPT = "NativeRoot.tar"
RECORD = "/Documents/.pinguin-installed.json"
TESTS = {"fextest": ("NativeFEXTest.log", "FEX test finished"), "selftest": ("NativeSelfTest.log", "self-test finished"),
         "vktest": ("NativeVulkanTest.log", "Vulkan test finished"),
         # A session, which runs until Stop: the first frame rate report shows the cube is drawing.
         "vkcube": ("NativeSession.log", "vulkan: presented"),
         "x86cube": ("NativeSession.log", "vulkan: presented"),
         # Only the PC glxgears, last in the session, reports this.
         "opengl": ("NativeSession.log", "vulkan: presented"),
         # The first frame rate report: of the window check, or of the game if that one fails.
         "godot": ("NativeSession.log", "vulkan: presented"),
         # The last of the three Java runs says so.
         "java": ("NativeSession.log", "probe: passed, all done"),
         "minecraft": ("NativeSession.log", "vulkan: presented")}
PIECE = 128 * 1024
DEBUGGER = "com.apple.internal.dt.remote.debugproxy"
JIT_PAGE = 16384


async def on_phone(host, action, what):
    """Runs action(livecontainer files, its bundle id), again after a dropped connection or while the phone sleeps."""
    waiting = False
    deadline = time.monotonic() + 600
    while True:
        try:
            async with await create_using_mobdev2(hostname=host, timeout=5) as device:
                async with InstallationProxyService(lockdown=device) as proxy:
                    apps = await proxy.get_apps(application_type="User")
                container = next((n for n in apps if n.startswith("com.kdt.livecontainer")), None)
                if not container:
                    raise SystemExit("LiveContainer is not installed on the phone")
                async with await HouseArrestService.create(device, container) as files:
                    return await action(files, container)
        except Exception as error:
            if time.monotonic() > deadline:
                raise SystemExit(f"Gave up {what}: {type(error).__name__}: {error}")
            if not waiting:
                print(f"Waiting for the phone ({what}): unlock it and keep it on this Wi-Fi. "
                      f"[{type(error).__name__}: {str(error)[:120]}]", flush=True)
                waiting = True
            await asyncio.sleep(5)


async def walk(files, path):
    found = []
    for name in await files.listdir(path):
        if name in (".", ".."):
            continue
        child = posixpath.join(path, name)
        if (await files.stat(child)).get("st_ifmt") == "S_IFDIR":
            found += await walk(files, child)
        else:
            found.append(child)
    return found


async def app_info(files):
    try:
        data = await files.get_file_contents(APP + "/LCAppInfo.plist")
    except Exception as error:
        if not await files.exists("/Documents"):
            raise
        raise SystemExit("Pinguin is not in LiveContainer yet: install the IPA there once by hand.") from error
    return data, plistlib.loads(data)


def support_directory(info):
    return f"/Documents/Data/Application/{info['LCDataUUID']}/Library/Application Support/Pinguin"


def checksum(local):
    crc = 0
    with local.open("rb") as source:
        while chunk := source.read(1 << 20):
            crc = zlib.crc32(chunk, crc)
    return f"{crc:08x}"


def part_of(remote, local):
    """Where `local` is copied before taking its place: named after its contents, so a retry can go on with it."""
    return f"{remote}.part-{checksum(local)}"


async def record_of(files, remote, local):
    """What identifies the copy of `local` now on the phone."""
    st = await files.stat(remote)
    return {"crc": checksum(local), "size": int(st["st_size"]), "modified": str(st.get("st_mtime"))}


async def unchanged(files, remote, local):
    if not await files.exists(RECORD) or not await files.exists(remote):
        return False
    kept = json.loads(await files.get_file_contents(RECORD))
    return kept == await record_of(files, remote, local)


async def copy(files, local, remote, part):
    """Copies in pieces, going on from what an interrupted attempt left: Wi-Fi drops cut long copies."""
    size = local.stat().st_size
    have = int((await files.stat(part))["st_size"]) if await files.exists(part) else 0
    if have > size:
        await files.rm_single(part, force=True)
        have = 0
    handle = await files.fopen(part, "a" if have else "w")
    try:
        with local.open("rb") as source:
            source.seek(have)
            while chunk := source.read(1 << 20):
                await files.fwrite(handle, chunk)
                have += len(chunk)
                if size > 32 << 20 and have % (32 << 20) < len(chunk):
                    print(f"    {have >> 20} of {size >> 20} MiB", flush=True)
    finally:
        await files.fclose(handle)
    if int((await files.stat(part))["st_size"]) != size:
        await files.rm_single(part, force=True)
        raise OSError(f"{remote} arrived incomplete")
    await files.rm_single(remote, force=True)  # a new file, never a rewrite of one that is mapped
    await files.rename(part, remote)


async def install(files, unpacked, keep):
    data, info = await app_info(files)
    keep.write_bytes(data)
    # First, so that a launch after an interrupted copy patches and signs again instead of running unpatched files.
    info["LCPatchRevision"] = -1
    fmt = plistlib.FMT_BINARY if data.startswith(b"bplist") else plistlib.FMT_XML
    await files.set_file_contents(APP + "/LCAppInfo.plist", plistlib.dumps(info, fmt=fmt))
    wanted = {APP + "/" + p.relative_to(unpacked).as_posix(): p for p in unpacked.rglob("*") if p.is_file()}
    parts = {remote: part_of(remote, local) for remote, local in wanted.items()}
    done = set(parts.values())
    for path in await walk(files, APP):
        if path not in wanted and path not in done and posixpath.relpath(path, APP) not in LIVECONTAINER_FILES:
            await files.rm_single(path, force=True)
    for remote, local in sorted(wanted.items()):
        name = posixpath.relpath(remote, APP)
        if name == KEPT and await unchanged(files, remote, local):
            print(f"  {name}: unchanged, kept", flush=True)
            continue
        print(f"  {name} ({local.stat().st_size >> 10} KiB)", flush=True)
        await files.makedirs(posixpath.dirname(remote))
        await copy(files, local, remote, parts[remote])
        if name == KEPT:
            await files.set_file_contents(RECORD, json.dumps(await record_of(files, remote, local)).encode())


# Where the app looks for the Godot engine (tools/build-godot.sh) and for Java: in the guest's home, which builds keep.
ENGINES = "NativeRoot/home/deck/.pinguin-godot"
JAVA = "NativeRoot/home/deck/.pinguin-java"


async def put_engine(files, local, place=ENGINES):
    info = (await app_info(files))[1]
    folder = f"{support_directory(info)}/{place}"
    remote = f"{folder}/{local.name}"
    if await files.exists(remote) and int((await files.stat(remote))["st_size"]) == local.stat().st_size:
        print(f"  {local.name}: already on the phone", flush=True)
        return
    print(f"  {local.name} ({local.stat().st_size >> 20} MiB)", flush=True)
    await files.makedirs(folder)
    await copy(files, local, remote, part_of(remote, local))


async def read(files, path, offset, length):
    handle = await files.fopen(path, "r")
    try:
        await files.fseek(handle, offset)
        data = bytearray()
        while len(data) < length:
            piece = await files.fread(handle, min(PIECE, length - len(data)))
            if not piece:
                break
            data += piece
        return bytes(data)
    finally:
        await files.fclose(handle)


async def finished_log(files, path, marker):
    """The log once it ends with the marker (its two ends when it is huge), else None."""
    if not await files.exists(path):
        return None
    size = int((await files.stat(path))["st_size"])
    if marker.encode() not in await read(files, path, max(0, size - 4096), 4096):
        return None
    if size <= 4 << 20:
        return await read(files, path, 0, size)
    return (await read(files, path, 0, 256 << 10) + f"\n... {size} bytes in all ...\n".encode()
            + await read(files, path, size - (256 << 10), 256 << 10))


class Debugger:
    """The few GDB remote protocol requests StikDebug's JIT script makes, to the phone's debugserver."""

    def __init__(self, connection):
        self.connection, self.buffer, self.acknowledge = connection, b"", True

    @staticmethod
    def packet(text):
        return b"$%s#%02x" % (text.encode(), sum(text.encode()) % 256)

    async def reply(self):
        while True:
            start = self.buffer.find(b"$")
            end = self.buffer.find(b"#", start + 1) if start >= 0 else -1
            if end >= 0 and len(self.buffer) >= end + 3:
                text = self.buffer[start + 1:end].decode("ascii", "replace")
                self.buffer = self.buffer[end + 3:]
                if self.acknowledge:
                    await self.connection.sendall(b"+")
                return text
            chunk = await self.connection.recv_any(65536)
            if not chunk:
                raise ConnectionError("debugserver closed the connection")
            self.buffer += chunk

    async def request(self, text):
        await self.connection.sendall(self.packet(text))
        answer = await self.reply()
        while answer.startswith("O") and answer != "OK":  # console output while the app runs
            answer = await self.reply()
        return answer

    async def authorize_jit(self, pid):
        """Attaches, waits for the app's `brk #0x69` (x0 and x1: its JIT region), makes the region's pages executable
        by writing a byte into each, steps past the breakpoint and detaches."""
        if await self.request("QStartNoAckMode") == "OK":
            self.acknowledge = False
        stop = await self.request(f"vAttach;{pid:x}")
        if not stop.startswith("T"):
            raise RuntimeError(f"cannot attach: {stop[:80]}")
        print("Debugger attached; waiting for Pinguin to ask for JIT.", flush=True)
        for _ in range(200):
            stop = await asyncio.wait_for(self.request("c"), 300)
            if not stop.startswith("T"):
                raise RuntimeError(f"the app ended before asking for JIT: {stop[:80]}")
            fields = dict(part.split(":", 1) for part in stop[3:].split(";") if ":" in part)
            if not all(key in fields for key in ("thread", "00", "01", "20")):
                continue
            x0, x1, pc = (int.from_bytes(bytes.fromhex(fields[key]), "little") & 0xFFFFFFFFFF
                          for key in ("00", "01", "20"))
            word = int.from_bytes(bytes.fromhex(await self.request(f"m{pc:x},4")), "little")
            if word != 0xD4200000 | 0x69 << 5:  # brk #0x69
                continue
            print(f"Authorizing {x1 >> 20} MiB of JIT memory.", flush=True)
            pages = [self.packet(f"M{address:x},1:69") for address in range(x0, x0 + x1, JIT_PAGE)]
            for first in range(0, len(pages), 128):
                batch = pages[first:first + 128]
                await self.connection.sendall(b"".join(batch))
                for _ in batch:
                    if (answer := await self.reply()) != "OK":
                        raise RuntimeError(f"cannot write a JIT page: {answer[:80]}")
            resume = (pc + 4).to_bytes(8, "little").hex()
            await self.request(f"P20={resume};thread:{fields['thread']};")
            await self.request("D")
            return
        raise RuntimeError("the app stopped 200 times without asking for JIT")


def tunnel(host):
    async def provider():
        lockdown = await create_using_mobdev2(hostname=host, timeout=5)
        return TunnelProvider(await CoreDeviceTunnelProxy.create(lockdown), lockdown)

    return UserspaceRsdTunnel(provider_factory=provider)


async def end_livecontainer(host, container):
    """Ends LiveContainer and the apps it runs, if any. LiveContainer keeps LCAppInfo.plist in memory: a copy left
    running through an install still sees the old patch revision, signs the new files without patching them, and
    iOS then refuses to start them ("its code signature is invalid"). Returns how many processes were ended."""
    async with tunnel(host) as phone:
        async with AppServiceService(phone) as apps:
            bundle = next((a.get("path") or a.get("url") for a in await apps.list_apps(include_default_apps=False)
                           if a.get("bundleIdentifier") == container), None)
            if not bundle:
                raise RuntimeError(f"{container} is not in the phone's app list")
            # ".../Bundle/Application/<its own UUID>/LiveContainer.app/": the same with or without /private or file://.
            inside = "/".join(bundle.rstrip("/").split("/")[-2:]) + "/"
            ended = 0
            for process in await apps.list_processes():
                url = process.get("executableURL") or {}
                path = url.get("relative", "") if isinstance(url, dict) else str(url)
                if inside in path:
                    await apps.send_signal_to_process(process["processIdentifier"], 9)
                    ended += 1
            return ended


async def start_with_jit(host, container, data_uuid):
    """Starts Pinguin in LiveContainer and gives it JIT, as tapping it and StikDebug would."""
    async with tunnel(host) as phone:
        async with AppServiceService(phone) as apps:
            # LiveContainer reads which app to open from its preferences, which these arguments override. Suspended,
            # so the debugger is there before LiveContainer checks for JIT.
            launched = await apps.launch_application(
                container, arguments=["-selected", APP_FOLDER, "-selectedContainer", data_uuid], kill_existing=True,
                start_suspended=True)
        connection = await phone.start_lockdown_service_without_checkin(DEBUGGER)
        try:
            await Debugger(connection).authorize_jit(launched["processToken"]["processIdentifier"])
        finally:
            await connection.close()


async def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default=os.environ.get("PINGUIN_PHONE"), help="the phone's address")
    parser.add_argument("--ipa", type=Path, help="default: the newest one in ios/build")
    parser.add_argument("--test", choices=TESTS, default="fextest")
    parser.add_argument("--no-install", action="store_true", help="only run the test with what is installed")
    parser.add_argument("--engine", type=Path, help="also copy this Godot engine (tools/build-godot.sh) to the phone")
    parser.add_argument("--java", type=Path, nargs="+",
                        help="also copy java-test.tar and minecraft.tar, for the java and minecraft tests, to the phone")
    parser.add_argument("--tap", action="store_true", help="do not start Pinguin; you tap it on the phone")
    options = parser.parse_args()
    if not options.host:
        parser.error("give the phone's address with --host or PINGUIN_PHONE")
    logs = BUILD / "device-logs"
    logs.mkdir(parents=True, exist_ok=True)
    log_name, marker = TESTS[options.test]

    if not options.no_install:
        with tempfile.TemporaryDirectory(prefix="pinguin-device-") as tmp:
            ipa = options.ipa or max(BUILD.glob("*.ipa"), key=lambda p: p.stat().st_mtime)
            with zipfile.ZipFile(ipa) as archive:
                members = [n for n in archive.namelist() if n.startswith("Payload/Pinguin.app/")]
                archive.extractall(tmp, members)
            unpacked = Path(tmp) / "Payload/Pinguin.app"
            build = plistlib.loads((unpacked / "Info.plist").read_bytes())["CFBundleVersion"]
            print(f"Installing build {build}.", flush=True)
            container = await on_phone(options.host, lambda files, name: name, "finding LiveContainer")
            try:
                if await asyncio.wait_for(end_livecontainer(options.host, container), 60):
                    print("  ended LiveContainer, which was running", flush=True)
            except Exception as error:
                print(f"  could not check whether LiveContainer runs: {type(error).__name__}: {error}\n"
                      "  If it does, close it in the app switcher after the install, before tapping Pinguin: a running "
                      "copy signs the new files without patching them.", flush=True)
            await on_phone(options.host, lambda files, _: install(files, unpacked, logs / "LCAppInfo.before.plist"),
                           "installing")

    if options.engine:
        await on_phone(options.host, lambda files, _: put_engine(files, options.engine), "copying the engine")
    for archive in options.java or []:
        await on_phone(options.host, lambda files, _: put_engine(files, archive, JAVA), "copying Java")

    async def ask(files, container):
        info = (await app_info(files))[1]
        support = support_directory(info)
        await files.rm_single(f"{support}/{log_name}", force=True)
        await files.set_file_contents(f"{support}/autorun", options.test.encode())
        return support, container, info["LCDataUUID"]

    support, container, data_uuid = await on_phone(options.host, ask, "asking for the test")
    started = False
    if not options.tap:
        try:
            await asyncio.wait_for(start_with_jit(options.host, container, data_uuid), 420)
            started = True
            print(f"Pinguin is running the {options.test}.", flush=True)
        except Exception as error:
            print(f"Could not start Pinguin from here: {type(error).__name__}: {error}", flush=True)
    if not started:
        print(f"\n>>> Now open LiveContainer and tap Pinguin. The {options.test} starts by itself. <<<\n", flush=True)

    deadline = time.monotonic() + 900
    data = None
    while data is None:
        if time.monotonic() > deadline:
            raise SystemExit("No result after 15 minutes. Did Pinguin open?")
        await asyncio.sleep(3)
        data = await on_phone(options.host, lambda files, _: finished_log(files, f"{support}/{log_name}", marker),
                              "the result")
    saved = logs / log_name
    saved.write_bytes(data)

    async def host_errors(files, _):
        path = f"{support}/NativeHost.log"
        if await files.exists(path):
            (logs / "NativeHost.log").write_bytes(await files.get_file_contents(path))

    await on_phone(options.host, host_errors, "the app's own errors")
    lines = [l.replace("PINGUIN ", "") for l in data.decode("utf-8", "replace").replace("\0", "").splitlines()]
    notable = [l for l in lines if any(w in l for w in ("PASS", "FAIL", " started", "finished", "error", " E "))
               and ") failed with -" not in l]
    print("\n".join(l[:200] for l in notable[:60]))
    print(f"\nFull log: {saved}")
    return 1 if any("FAIL" in l for l in lines) else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
