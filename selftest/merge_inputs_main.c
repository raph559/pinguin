// Runs vk/merge_inputs.c on a SPIR-V file: writes the result and exits 0, or exits 2 if it left the shader alone.
#include "merge_inputs.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 3) return 1;
    static uint32_t code[1 << 16];
    FILE *in = fopen(argv[1], "rb");
    if (!in) return 1;
    size_t words = fread(code, 4, sizeof(code) / 4, in), merged_words = 0;
    fclose(in);
    uint32_t *merged = pinguin_spirv_merge_inputs(code, words, &merged_words);
    if (!merged) return 2;
    FILE *out = fopen(argv[2], "wb");
    if (!out || fwrite(merged, 4, merged_words, out) != merged_words) return 1;
    fclose(out);
    free(merged);
    return 0;
}
