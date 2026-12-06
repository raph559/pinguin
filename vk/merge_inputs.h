// Puts fragment inputs that share a location back into one, for drivers that cannot keep them apart.
#ifndef PINGUIN_MERGE_INPUTS_H
#define PINGUIN_MERGE_INPUTS_H

#include <stddef.h>
#include <stdint.h>

// If the SPIR-V module is a fragment shader with several float inputs at one location (each its own components), a
// rewritten module with one four-component input there, to be freed by the caller; its length in words goes to
// *merged_words. NULL if there is nothing to merge or the shader uses such an input in a way this does not rewrite.
uint32_t *pinguin_spirv_merge_inputs(const uint32_t *code, size_t words, size_t *merged_words);

#endif
