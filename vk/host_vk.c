// Host side of the Vulkan forwarding: the hostcall table for vk/generated/vk_functions.h. Guest pointers are host
// pointers, so structures, handles and mapped memory pass through unchanged.
#include "host_vk.h"
#include "generated/vk_functions.h"
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

#define TABLE_SIZE (MD_VK_FIRST + MD_VK_HELPERS + MD_VK_COUNT)

static md_native_hostcall table[TABLE_SIZE];

static uint32_t host_has(uint32_t position) {
    return position < MD_VK_COUNT && table[MD_VK_FIRST + MD_VK_HELPERS + position].fn != NULL;
}

const md_native_hostcall *md_vk_host_table(void *vulkan, const md_native_hostcall *gl, size_t gl_count,
                                           size_t *count) {
    if (gl && gl_count <= MD_VK_FIRST) memcpy(table, gl, gl_count * sizeof(*gl));
    table[MD_VK_FIRST] = (md_native_hostcall){(const void *)host_has, "uu"};
    // Only what the library exports is offered: MoltenVK, linked directly, exports everything it implements, while a
    // Linux loader exports just the core and window system functions.
    for (int i = 0; i < MD_VK_COUNT; i++) {
        void *fn = md_vk_functions[i].refused ? NULL : dlsym(vulkan, md_vk_functions[i].name);
        table[MD_VK_FIRST + MD_VK_HELPERS + i] = (md_native_hostcall){fn, md_vk_functions[i].sig};
    }
    *count = TABLE_SIZE;
    return table;
}
