// MoltenVK (the build UTM ships) translates a fragment shader whose inputs share a location, each with its own
// components, into Metal inputs of the same name when the vertex shader wrote the location as one: Metal refuses it.
// zink makes such inputs when only some components of a varying are read. They become one four-component input, and
// every read takes its components out of it.
#include "merge_inputs.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OP_NAME = 5, OP_ENTRY_POINT = 15, OP_TYPE_FLOAT = 22, OP_TYPE_VECTOR = 23, OP_TYPE_POINTER = 32,
    OP_VARIABLE = 59, OP_LOAD = 61, OP_ACCESS_CHAIN = 65, OP_IN_BOUNDS_ACCESS_CHAIN = 66, OP_DECORATE = 71,
    OP_VECTOR_SHUFFLE = 79, OP_COMPOSITE_EXTRACT = 81, OP_FUNCTION = 54,
};
enum { DECORATION_NO_PERSPECTIVE = 13, DECORATION_FLAT = 14, DECORATION_CENTROID = 16, DECORATION_SAMPLE = 17,
       DECORATION_LOCATION = 30, DECORATION_COMPONENT = 31 };
enum { STORAGE_INPUT = 1, MODEL_FRAGMENT = 4, MAX_INPUTS = 64 };

struct input {
    uint32_t id, location, component, size, interpolation;  // size: components; interpolation: decoration bits
    uint32_t merged;                                       // the variable that replaces it, 0 if it stays
};

struct module {
    const uint32_t *code;
    size_t words;
    uint32_t bound;
    // Per id: the instruction that made it, for types (index into code, 0 if not a type we follow).
    uint32_t *made;
    struct input inputs[MAX_INPUTS];
    size_t ninputs;
};

#define LENGTH(word) ((word) >> 16)
#define OPCODE(word) ((word) & 0xffff)

static struct input *input_of(struct module *m, uint32_t id) {
    for (size_t i = 0; i < m->ninputs; i++)
        if (m->inputs[i].id == id) return &m->inputs[i];
    return NULL;
}

static struct input *merged_input(struct module *m, uint32_t id) {
    struct input *in = input_of(m, id);
    return in && in->merged ? in : NULL;
}

// Finds the fragment inputs made of 32-bit floats and their decorations. False if this is not a module to touch.
static bool scan(struct module *m) {
    bool fragment = false;
    size_t at;
    for (at = 5; at < m->words; at += LENGTH(m->code[at])) {
        const uint32_t *w = &m->code[at];
        uint32_t n = LENGTH(w[0]), op = OPCODE(w[0]);
        if (!n || at + n > m->words) return false;
        if (op == OP_ENTRY_POINT) fragment = w[1] == MODEL_FRAGMENT;
        if ((op == OP_TYPE_FLOAT || op == OP_TYPE_VECTOR || op == OP_TYPE_POINTER) && w[1] < m->bound)
            m->made[w[1]] = (uint32_t)at;
        if (op == OP_VARIABLE && w[3] == STORAGE_INPUT && w[1] < m->bound && m->made[w[1]] && m->ninputs < MAX_INPUTS) {
            const uint32_t *pointer = &m->code[m->made[w[1]]];
            uint32_t pointee = pointer[3];
            if (pointee >= m->bound || !m->made[pointee]) continue;
            const uint32_t *type = &m->code[m->made[pointee]];
            uint32_t size = 1, scalar = pointee;
            if (OPCODE(type[0]) == OP_TYPE_VECTOR) {
                size = type[3];
                scalar = type[2];
            }
            if (scalar >= m->bound || !m->made[scalar]) continue;
            const uint32_t *component = &m->code[m->made[scalar]];
            if (OPCODE(component[0]) != OP_TYPE_FLOAT || component[2] != 32) continue;
            m->inputs[m->ninputs++] = (struct input){.id = w[2], .location = UINT32_MAX, .size = size};
        }
    }
    if (!fragment) return false;
    for (at = 5; at < m->words; at += LENGTH(m->code[at])) {
        const uint32_t *w = &m->code[at];
        if (OPCODE(w[0]) != OP_DECORATE) continue;
        struct input *in = input_of(m, w[1]);
        if (!in) continue;
        uint32_t decoration = w[2];
        if (decoration == DECORATION_LOCATION) in->location = w[3];
        else if (decoration == DECORATION_COMPONENT) in->component = w[3];
        else if (decoration == DECORATION_FLAT || decoration == DECORATION_NO_PERSPECTIVE ||
                 decoration == DECORATION_CENTROID || decoration == DECORATION_SAMPLE)
            in->interpolation |= 1u << decoration;
    }
    return true;
}

// Whether word i of an instruction is a number rather than an id, for the instructions shaders commonly hold.
static bool literal(uint32_t op, uint32_t i) {
    switch (op) {
    case 8: return i >= 2;                              // OpLine
    case 12: return i == 4;                             // OpExtInst: which instruction
    case OP_LOAD: return i >= 4;                        // memory operands
    case 62: return i >= 3;                             // OpStore
    case OP_VECTOR_SHUFFLE: return i >= 5;
    case OP_COMPOSITE_EXTRACT: return i >= 4;
    case 82: return i >= 5;                             // OpCompositeInsert
    case 246: return i >= 3;                            // OpLoopMerge
    case 247: return i >= 2;                            // OpSelectionMerge
    default: return false;
    }
}

// Whether every use of a variable to be merged is a load, or an access chain into one that starts at component 0. A
// number mistaken for an id only means the shader is left as it is.
static bool uses_can_be_rewritten(struct module *m) {
    bool in_function = false;
    for (size_t at = 5; at < m->words; at += LENGTH(m->code[at])) {
        const uint32_t *w = &m->code[at];
        uint32_t n = LENGTH(w[0]), op = OPCODE(w[0]);
        if (op == OP_FUNCTION) in_function = true;
        if (!in_function) continue;
        for (uint32_t i = 1; i < n; i++) {
            if (literal(op, i)) continue;
            struct input *in = merged_input(m, w[i]);
            if (!in) continue;
            bool load = op == OP_LOAD && i == 3;
            bool chain = (op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && i == 3 && !in->component;
            if (!load && !chain) return false;
        }
    }
    return true;
}

// The id of a type with exactly these operands, 0 if the module has none.
static uint32_t find_type(struct module *m, uint32_t op, uint32_t first, uint32_t second) {
    for (size_t at = 5; at < m->words; at += LENGTH(m->code[at])) {
        const uint32_t *w = &m->code[at];
        if (OPCODE(w[0]) == op && LENGTH(w[0]) == 4 && w[2] == first && w[3] == second) return w[1];
    }
    return 0;
}

uint32_t *pinguin_spirv_merge_inputs(const uint32_t *code, size_t words, size_t *merged_words) {
    if (words < 5 || code[0] != 0x07230203) return NULL;
    struct module m = {.code = code, .words = words, .bound = code[3]};
    if (m.bound > (1u << 22) || !(m.made = calloc(m.bound, sizeof(*m.made)))) return NULL;
    uint32_t *out = NULL;
    if (!scan(&m)) goto done;

    // Groups of two or more inputs at one location, interpolated alike; each group's variable gets a new id.
    uint32_t next = m.bound, float_type = 0;
    size_t groups = 0;
    for (size_t i = 0; i < m.ninputs; i++) {
        struct input *first = &m.inputs[i];
        if (first->merged || first->location == UINT32_MAX) continue;
        size_t others = 0;
        bool alike = true;
        for (size_t j = i + 1; j < m.ninputs; j++)
            if (m.inputs[j].location == first->location) {
                others++;
                alike &= m.inputs[j].interpolation == first->interpolation;
            }
        if (!others || !alike) continue;
        uint32_t id = next++;
        for (size_t j = i; j < m.ninputs; j++)
            if (m.inputs[j].location == first->location) m.inputs[j].merged = id;
        groups++;
    }
    if (!groups) goto done;
    if (!uses_can_be_rewritten(&m)) {
        fprintf(stderr, "vulkan: shader inputs share a location and are used in a way that is not rewritten\n");
        goto done;
    }

    for (size_t at = 5; at < words && !float_type; at += LENGTH(code[at]))
        if (OPCODE(code[at]) == OP_TYPE_FLOAT && code[at + 2] == 32) float_type = code[at + 1];
    uint32_t vector = find_type(&m, OP_TYPE_VECTOR, float_type, 4), new_vector = 0;
    if (!vector) vector = new_vector = next++;
    uint32_t pointer = new_vector ? 0 : find_type(&m, OP_TYPE_POINTER, STORAGE_INPUT, vector), new_pointer = 0;
    if (!pointer) pointer = new_pointer = next++;

    // Each load grows by at most nine words; the new types and variables are few.
    out = malloc((words * 4 + 4 * MAX_INPUTS + 64) * sizeof(*out));
    if (!out) goto done;
    memcpy(out, code, 5 * sizeof(*out));
    size_t n = 5;
    bool declared = false;
    for (size_t at = 5; at < words; at += LENGTH(code[at])) {
        const uint32_t *w = &code[at];
        uint32_t length = LENGTH(w[0]), op = OPCODE(w[0]);
        struct input *in;
        if (op == OP_FUNCTION && !declared) {
            // Every type is declared by now: the new ones and the variables go before the first function.
            if (new_vector) { uint32_t t[] = {4u << 16 | OP_TYPE_VECTOR, vector, float_type, 4}; memcpy(out + n, t, sizeof(t)); n += 4; }
            if (new_pointer) { uint32_t t[] = {4u << 16 | OP_TYPE_POINTER, pointer, STORAGE_INPUT, vector}; memcpy(out + n, t, sizeof(t)); n += 4; }
            for (size_t i = 0; i < m.ninputs; i++) {
                uint32_t id = m.inputs[i].merged;
                bool seen = false;
                for (size_t j = 0; j < i; j++) seen |= m.inputs[j].merged == id;
                if (!id || seen) continue;
                uint32_t v[] = {4u << 16 | OP_VARIABLE, pointer, id, STORAGE_INPUT};
                memcpy(out + n, v, sizeof(v));
                n += 4;
            }
            declared = true;
        }
        if (op == OP_ENTRY_POINT) {
            // Model, function, name, then the interface: each merged variable takes the place of its parts.
            size_t start = n, name = 3;
            while (name < length && !(w[name] >> 24 == 0 || (w[name] >> 16 & 0xff) == 0 || (w[name] >> 8 & 0xff) == 0 ||
                                      (w[name] & 0xff) == 0))
                name++;
            for (size_t i = 0; i <= name && i < length; i++) out[n++] = w[i];
            for (size_t i = name + 1; i < length; i++) {
                uint32_t id = (in = merged_input(&m, w[i])) ? in->merged : w[i];
                bool listed = false;
                for (size_t j = start + name + 1; j < n; j++) listed |= out[j] == id;
                if (!listed) out[n++] = id;
            }
            out[start] = (uint32_t)(n - start) << 16 | OP_ENTRY_POINT;
            continue;
        }
        if ((op == OP_NAME || op == OP_DECORATE) && (in = merged_input(&m, w[1]))) {
            // The first part's location and interpolation describe the merged variable; the rest goes.
            bool first = true;
            for (struct input *other = m.inputs; other < in; other++) first &= other->merged != in->merged;
            if (op == OP_DECORATE && first && w[2] != DECORATION_COMPONENT) {
                memcpy(out + n, w, length * sizeof(*out));
                out[n + 1] = in->merged;
                n += length;
            }
            continue;
        }
        if (op == OP_VARIABLE && merged_input(&m, w[2])) continue;
        if (op == OP_LOAD && (in = merged_input(&m, w[3]))) {
            uint32_t whole = next++;
            uint32_t load[] = {4u << 16 | OP_LOAD, vector, whole, in->merged};
            memcpy(out + n, load, sizeof(load));
            n += 4;
            if (in->size == 1) {
                uint32_t take[] = {5u << 16 | OP_COMPOSITE_EXTRACT, w[1], w[2], whole, in->component};
                memcpy(out + n, take, sizeof(take));
                n += 5;
            } else {
                out[n++] = (5 + in->size) << 16 | OP_VECTOR_SHUFFLE;
                out[n++] = w[1];
                out[n++] = w[2];
                out[n++] = whole;
                out[n++] = whole;
                for (uint32_t c = 0; c < in->size; c++) out[n++] = in->component + c;
            }
            continue;
        }
        memcpy(out + n, w, length * sizeof(*out));
        if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && (in = merged_input(&m, w[3])))
            out[n + 3] = in->merged;
        n += length;
    }
    out[3] = next;
    *merged_words = n;
done:
    free(m.made);
    return out;
}
