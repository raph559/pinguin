"""Generates the Vulkan forwarding tables from the Khronos header vulkan_core.h.

Writes vk/generated/vk_functions.h (name and hostcall signature of every function, sorted by name, in hostcall
order, and the names of the header's extensions) and vk/generated/vk_stubs.S (libvulkan's entry points; for the ones vk/guest_vulkan.c wraps, only hidden
hostcall_* entry points; none for the window system ones vk/guest_wsi.c implements). Run it after the header changes:
    python3 vk/gen.py ~/.cache/pinguin/khr/usr/include
"""

from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
OUT = HERE / "generated"
# Hostcall indexes: PINGUIN_VK_FIRST + 0 to + 4 are the layer's "has", "device has", "present", "frame depth" and
# "present depth" helpers (vk/host_vk.c), functions start at + 16. GL's are all below (gl/gen.py).
FIRST = 2048
HELPERS = 16
# Functions the guest library wraps (vk/guest_vulkan.c).
CUSTOM = {"vkDestroyDevice", "vkGetDeviceQueue", "vkGetDeviceQueue2",
          "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkEnumerateInstanceExtensionProperties",
          "vkEnumerateInstanceLayerProperties", "vkEnumerateDeviceExtensionProperties",
          "vkEnumerateDeviceLayerProperties", "vkCreateInstance", "vkCreateDevice", "vkQueueSubmit", "vkQueueSubmit2",
          "vkQueueSubmit2KHR", "vkQueueBindSparse", "vkCmdBindPipeline", "vkGetPhysicalDeviceFeatures",
          "vkGetPhysicalDeviceFeatures2", "vkGetPhysicalDeviceFeatures2KHR", "vkCreateShaderModule"}
# What the guest library implements without the host: the window system (vk/guest_wsi.c), so the host never sees a
# surface or a swapchain, and the debug extensions (vk/guest_debug.c), so it never calls guest functions.
GUEST = {"vkCreateDebugReportCallbackEXT", "vkDestroyDebugReportCallbackEXT", "vkDebugReportMessageEXT",
         "vkCreateDebugUtilsMessengerEXT", "vkDestroyDebugUtilsMessengerEXT", "vkSubmitDebugUtilsMessageEXT",
         "vkSetDebugUtilsObjectNameEXT", "vkSetDebugUtilsObjectTagEXT", "vkQueueBeginDebugUtilsLabelEXT",
         "vkQueueEndDebugUtilsLabelEXT", "vkQueueInsertDebugUtilsLabelEXT", "vkCmdBeginDebugUtilsLabelEXT",
         "vkCmdEndDebugUtilsLabelEXT", "vkCmdInsertDebugUtilsLabelEXT",
         "vkDestroySurfaceKHR", "vkGetPhysicalDeviceSurfaceSupportKHR", "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
         "vkGetPhysicalDeviceSurfaceFormatsKHR", "vkGetPhysicalDeviceSurfacePresentModesKHR",
         "vkGetPhysicalDevicePresentRectanglesKHR", "vkGetDeviceGroupSurfacePresentModesKHR",
         "vkGetDeviceGroupPresentCapabilitiesKHR", "vkCreateSwapchainKHR", "vkDestroySwapchainKHR",
         "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR", "vkAcquireNextImage2KHR", "vkQueuePresentKHR"}
# Never handed out, and returning zero: every other function that takes a surface or a swapchain, some inside a
# structure.
REFUSED = re.compile(r"Surface\w*2(KHR|EXT)$|ReleaseSwapchainImages")
WINDOW_TYPES = re.compile(r"\bVk(Surface|Swapchain)KHR\b")

C_TYPES = {"void": "v", "int8_t": "c", "uint8_t": "b", "int16_t": "h", "uint16_t": "H", "uint32_t": "u",
           "int32_t": "i", "uint64_t": "l", "int64_t": "l", "size_t": "l", "float": "f", "double": "d", "int": "i"}
DECL = re.compile(r"^VKAPI_ATTR\s+(.+?)\s+VKAPI_CALL\s+(\w+)\s*\((.*?)\);", re.M | re.S)


def header_types(text):
    """Signature letters of the header's own types, from its typedefs."""
    types = dict(C_TYPES)
    for name in re.findall(r"^VK_DEFINE(?:_NON_DISPATCHABLE)?_HANDLE\((\w+)\)", text, re.M):
        types[name] = "p"
    for name in re.findall(r"^typedef enum (\w+)", text, re.M):
        types[name] = "i"
    for name in re.findall(r"VKAPI_PTR \*(PFN_\w+)\)", text):
        types[name] = "p"
    aliases = re.findall(r"^typedef (\w+) (\w+);", text, re.M)
    # Aliases may name a type defined later in this pass.
    for _ in range(3):
        for target, name in aliases:
            if target in types:
                types[name] = types[target]
    return types


def code(types, ctype, function):
    ctype = re.sub(r"\b(const|struct)\b", "", ctype).strip()
    if "*" in ctype:
        return "p"
    if ctype not in types:
        raise SystemExit(f"{function}: unknown type {ctype!r}")
    return types[ctype]


def extensions(include):
    """The extensions vulkan_core.h declares: the guest library has every command of these, and of no others."""
    text = (include / "vulkan/vulkan_core.h").read_text()
    return sorted(set(re.findall(r'^#define VK_\w+_EXTENSION_NAME\s+"(\w+)"', text, re.M)))


def parse(include):
    text = (include / "vulkan/vulkan_core.h").read_text()
    types = header_types(text)
    functions = {}
    for ret, name, params in DECL.findall(text):
        sig = code(types, ret, name)
        allocator = None
        general = 0  # integer registers used by the arguments so far
        window = False
        params = " ".join(params.split())
        for p in params.split(",") if params != "void" else []:
            p = p.strip()
            # An array parameter is passed as a pointer.
            array = re.search(r"\s*\[[^\]]*\]$", p)
            if array:
                p = p[:array.start()]
            ctype = re.match(r"(.*?)\s*\w+$", p).group(1) + ("*" if array else "")
            letter = code(types, ctype, name)
            window = window or bool(WINDOW_TYPES.search(ctype))
            if re.match(r"const VkAllocationCallbacks\s*\*", ctype):
                if general > 7:
                    raise SystemExit(f"{name}: pAllocator is passed on the stack")
                allocator = general
            sig += letter
            general += letter not in "fd"
        refused = name not in GUEST and (window or bool(REFUSED.search(name)))
        functions[name] = (sig, allocator, refused)
    return functions


def main():
    functions = parse(Path(sys.argv[1]))
    names = sorted(functions)
    OUT.mkdir(exist_ok=True)
    header = ["// Generated by vk/gen.py from vulkan_core.h. Hostcall index = PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + position.",
              "#pragma once", f"#define PINGUIN_VK_FIRST {FIRST}", f"#define PINGUIN_VK_HELPERS {HELPERS}",
              f"#define PINGUIN_VK_COUNT {len(names)}",
              "// Name, hostcall signature (core/hostcall.h), whether the function is never handed out, and whether the",
              "// guest library implements it without the host.",
              "static const struct { const char *name; const char *sig; int refused; int guest; } pinguin_vk_functions[] = {"]
    header += [f'    {{"{n}", "{functions[n][0]}", {int(functions[n][2])}, {int(n in GUEST)}}},' for n in names]
    header += ["};", ""]
    known = extensions(Path(sys.argv[1]))
    header += ["// The extensions the header declares, sorted: a host's newer ones have commands this library lacks.",
               f"#define PINGUIN_VK_EXTENSION_COUNT {len(known)}",
               "static const char *const pinguin_vk_extensions[] = {"]
    header += [f'    "{e}",' for e in known]
    header += ["};", ""]
    (OUT / "vk_functions.h").write_text("\n".join(header), newline="\n")

    stubs = ["// Generated by vk/gen.py.", "    .text", "    .p2align 2", ".Lhostcall:", "    mov x8, #0x4d44",
             "    svc #0", "    ret"]
    entries = []
    for i, name in enumerate(names):
        _, allocator, refused = functions[name]
        if name in GUEST:
            entries.append(name)
            continue
        if name in CUSTOM:
            labels = [f"hostcall_{name}"]
            stubs += [f"    .globl hostcall_{name}", f"    .hidden hostcall_{name}"]
            entries.append(name)
        else:
            labels = [name, f"hostcall_{name}"]
            stubs += [f"    .globl {name}", f"    .globl hostcall_{name}", f"    .hidden hostcall_{name}"]
            entries.append(f"hostcall_{name}")
        for label in labels:
            stubs += [f"    .type {label}, %function", f"{label}:"]
        if refused:
            stubs += ["    mov x0, #0", "    ret"]
            continue
        # The host must not call guest allocation callbacks.
        if allocator is not None:
            stubs.append(f"    mov x{allocator}, #0")
        stubs += [f"    mov x16, #{FIRST + HELPERS + i}", "    b .Lhostcall"]
    for i, helper in enumerate(("hostcall_vk_has", "hostcall_vk_device_has", "hostcall_vk_present",
                                "hostcall_vk_frame_depth", "hostcall_vk_present_depth")):
        stubs += [f"    .globl {helper}", f"    .hidden {helper}", f"    .type {helper}, %function", f"{helper}:",
                  f"    mov x16, #{FIRST + i}", "    b .Lhostcall"]
    # Entry point addresses by position, for the GetProcAddr functions.
    stubs += ['    .section .data.rel.ro, "aw"', "    .p2align 3", "    .globl hostcall_vk_entries",
              "    .hidden hostcall_vk_entries", "hostcall_vk_entries:"] + [f"    .quad {e}" for e in entries]
    stubs.append('    .section .note.GNU-stack, "", %progbits')
    (OUT / "vk_stubs.S").write_text("\n".join(stubs) + "\n", newline="\n")
    missing = (GUEST | CUSTOM) - set(names)
    if missing:
        raise SystemExit(f"not in the header: {sorted(missing)}")
    print(f"{len(names)} Vulkan functions, {sum(f[1] is not None for f in functions.values())} with an allocator, "
          f"refused: {' '.join(n for n in names if functions[n][2])}")


if __name__ == "__main__":
    main()
