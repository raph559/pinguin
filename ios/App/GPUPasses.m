// The game's GPU time by pass (GPUPasses.h). MoltenVK turns a guest's Vulkan into Metal command buffers on the device's
// own classes, so creating their encoders is hooked like the app's commit (main.m time_gpu): each render pass gets
// timestamps at the start and end of its vertex and fragment work, each blit and compute pass at its start and end
// (MTLCounterSampleBuffer at stage boundaries, Apple GPUs' sampling point). The pass is known by what it draws into, read
// from its descriptor. Nothing is added to the game's work: no encoder, no split pass, the same descriptor otherwise.
// Whatever the timestamps give, each command buffer's own GPU time (GPUStartTime, GPUEndTime) is reported with the
// passes it holds, which already shows where the time goes when the timestamps do not. The draws of each render pass
// (and the vertices they draw) are counted by hooks on its encoder's class, so a pass's time can be told apart into
// what each draw costs and what its geometry costs.
#import "GPUPasses.h"
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <string.h>

enum { KindRender, KindBlit, KindCompute, Kinds, KindOther = 255 };
static const char *const KindNames[Kinds] = {"render", "blit", "compute"};

// What a pass draws into: the size of its first attachment, its colour attachments (how many, the first's format and
// sample count, how many it loads, clears and stores) and its depth (format; load 0 don't care, 1 load, 2 clear; store
// 1 or 0). Compared bytewise, so always cleared first. Blit and compute passes are one kind each.
typedef struct {
    uint8_t kind, colors, loaded, cleared, stored, depthLoad, depthStore, samples;
    uint16_t format, depthFormat;
    uint32_t width, height;
} PassKey;
_Static_assert(sizeof(PassKey) == 20, "PassKey has no padding");

#define CLASSES 64         // kinds of pass a session keeps; the last one takes any more
#define RECORDS 8192       // passes in flight (seconds of a game's)
#define BUFFER_KINDS 32    // kinds of command buffer a window keeps; the last one takes any more
#define BUFFER_SHOWN 12    // the passes a buffer kind lists
#define TOP_CLASSES 12
#define TOP_BUFFERS 5

typedef struct {
    PassKey key;
    uint64_t passes, timed, span, vertex, fragment, pixels;  // this window's; span, vertex and fragment in GPU ticks
    // Render passes whose draws were counted, those of them that drew nothing, and their draws (indirect ones too)
    // and vertices (indices for indexed draws, times instances; an indirect draw's are not known).
    uint64_t counted, empty, draws, indirect, vertices;
    uint64_t timedDraws;  // the draws of the passes timed (for the time a draw)
} PassClass;

typedef struct {
    uint32_t serial;  // the record's number: its slot is reused after RECORDS more
    int32_t sample;   // its first timestamp sample, or -1
    uint16_t cls;
    uint8_t kind;
    uint8_t counted;  // a render pass whose encoder has the draw hooks
} PassRecord;

typedef struct {
    uint64_t hash;
    uint16_t first[BUFFER_SHOWN];
    uint32_t passes;
    uint64_t count, ns;  // this window's buffers of this kind and their GPU time
} BufferKind;

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static id<MTLCommandQueue> app_queue, ignored_queue;
static id<MTLDevice> device;
static id<MTLCounterSampleBuffer> samples;
static NSUInteger sample_count, sample_next;
static NSString *unavailable;  // why passes are not timed
static PassClass classes[CLASSES];
static unsigned class_count;
static PassRecord records[RECORDS];
static uint32_t record_next;
// Each record's draws, added by the draw hooks on the thread encoding its pass (without the lock); zeroed with it.
static _Atomic uint32_t record_draws[RECORDS], record_indirect[RECORDS];
static _Atomic uint64_t record_vertices[RECORDS];
static BufferKind buffer_kinds[BUFFER_KINDS];
static unsigned buffer_kind_count;
// Passes whose timestamps were refused, by kind: none read (0 or an error), outside their command buffer's time on the
// GPU, or ending before they start. Render passes that drew nothing are counted apart (they need not be timed).
enum { RejectNone, RejectOutside, RejectReversed, Rejects };
static uint64_t lost_records, rejected[Kinds][Rejects], untimed[Kinds], empty_untimed;
static atomic_bool active, timing;  // active: the hooks record passes; timing: this window's passes get timestamps
static atomic_bool broken;          // a pass would not take its timestamps: none are taken from then on
// The GPU's clock against the host's (CACurrentMediaTime, the base of GPUStartTime): the last sample of both, and the
// seconds a tick from the one before.
static double calibrated_host, seconds_per_tick;
static MTLTimestamp calibrated_tick;
static char list_key;
static _Thread_local int in_hook;
// The game's render encoder this thread is encoding into and its record: the draw hooks count the draws made on it.
// Cleared by any other encoder made on the thread (an encoder's address can come back for the next one).
static _Thread_local struct {
    void *encoder;
    uint32_t serial;
    int inside;  // in a counted draw: one the driver makes from it through another hooked call is not counted again
} draw_state;
static _Atomic uintptr_t draw_class;  // the render encoder class whose draws are hooked (a Class), 0 before
static unsigned draw_hooks;           // how many of its draw calls are (set before draw_class)

static id (*original_render)(id, SEL, MTLRenderPassDescriptor *);
static id (*original_blit)(id, SEL);
static id (*original_compute)(id, SEL);
static id (*original_compute_type)(id, SEL, MTLDispatchType);

// Under lock: the class of `key`, added if new.
static uint16_t class_of(const PassKey *key) {
    for (unsigned i = 0; i < class_count; i++)
        if (!memcmp(&classes[i].key, key, sizeof(*key))) return (uint16_t)i;
    if (class_count < CLASSES - 1) {
        memset(&classes[class_count], 0, sizeof(classes[class_count]));
        classes[class_count].key = *key;
        return (uint16_t)class_count++;
    }
    if (class_count == CLASSES - 1) {
        memset(&classes[CLASSES - 1], 0, sizeof(classes[CLASSES - 1]));
        classes[CLASSES - 1].key.kind = KindOther;
        class_count = CLASSES;
    }
    return CLASSES - 1;
}

// Whether this window's passes get timestamps. `samples` is set once, before the hooks, and never changed.
static BOOL can_time(void) {
    return samples && !atomic_load_explicit(&broken, memory_order_relaxed) &&
           atomic_load_explicit(&timing, memory_order_relaxed);
}

// A pass of `buffer`: its record, and `wanted` timestamp samples when this window times passes (else -1).
static int32_t record_pass(id buffer, const PassKey *key, unsigned wanted, uint32_t *serial) {
    int32_t sample = -1;
    os_unfair_lock_lock(&lock);
    uint16_t cls = class_of(key);
    if (wanted && can_time()) {
        if (sample_next + wanted > sample_count) sample_next = 0;
        sample = (int32_t)sample_next;
        sample_next += wanted;
    }
    *serial = record_next++;
    records[*serial % RECORDS] = (PassRecord){*serial, sample, cls, key->kind, 0};
    atomic_store_explicit(&record_draws[*serial % RECORDS], 0, memory_order_relaxed);
    atomic_store_explicit(&record_indirect[*serial % RECORDS], 0, memory_order_relaxed);
    atomic_store_explicit(&record_vertices[*serial % RECORDS], 0, memory_order_relaxed);
    os_unfair_lock_unlock(&lock);
    NSMutableData *list = objc_getAssociatedObject(buffer, &list_key);
    if (!list) {
        list = [NSMutableData dataWithCapacity:32 * sizeof(uint32_t)];
        objc_setAssociatedObject(buffer, &list_key, list, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    [list appendBytes:serial length:sizeof(*serial)];
    return sample;
}

// The timestamps could not be attached: the pass is not timed, and no pass is from now on.
static void untime(uint32_t serial, NSString *why) {
    os_unfair_lock_lock(&lock);
    if (records[serial % RECORDS].serial == serial) records[serial % RECORDS].sample = -1;
    atomic_store(&broken, true);
    unavailable = why;
    os_unfair_lock_unlock(&lock);
}

static PassKey render_key(MTLRenderPassDescriptor *descriptor) {
    PassKey key;
    memset(&key, 0, sizeof(key));
    key.kind = KindRender;
    id<MTLTexture> first = nil;
    NSUInteger level = 0;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *colour = descriptor.colorAttachments[i];
        id<MTLTexture> texture = colour.texture;
        if (!texture) continue;
        if (!first) {
            first = texture;
            level = colour.level;
            key.format = (uint16_t)texture.pixelFormat;
            key.samples = (uint8_t)texture.sampleCount;
        }
        key.colors++;
        if (colour.loadAction == MTLLoadActionLoad) key.loaded++;
        else if (colour.loadAction == MTLLoadActionClear) key.cleared++;
        if (colour.storeAction == MTLStoreActionStore || colour.storeAction == MTLStoreActionStoreAndMultisampleResolve)
            key.stored++;
    }
    MTLRenderPassAttachmentDescriptor *depth = descriptor.depthAttachment;
    if (!depth.texture) depth = descriptor.stencilAttachment;
    id<MTLTexture> texture = depth.texture;
    if (texture) {
        if (!first) {
            first = texture;
            level = depth.level;
            key.samples = (uint8_t)texture.sampleCount;
        }
        key.depthFormat = (uint16_t)texture.pixelFormat;
        key.depthLoad = depth.loadAction == MTLLoadActionLoad ? 1 : depth.loadAction == MTLLoadActionClear ? 2 : 0;
        key.depthStore = depth.storeAction == MTLStoreActionStore ||
                         depth.storeAction == MTLStoreActionStoreAndMultisampleResolve;
    }
    if (first) {
        key.width = (uint32_t)MAX(first.width >> level, 1u);
        key.height = (uint32_t)MAX(first.height >> level, 1u);
    } else {
        key.width = (uint32_t)descriptor.renderTargetWidth;
        key.height = (uint32_t)descriptor.renderTargetHeight;
    }
    return key;
}

static BOOL ours(id buffer) {
    if (!atomic_load_explicit(&active, memory_order_relaxed) || in_hook) return YES;
    id<MTLCommandQueue> queue = [(id<MTLCommandBuffer>)buffer commandQueue];
    return queue == app_queue || queue == ignored_queue;
}

void GPUPassesIgnore(id<MTLCommandQueue> queue) {
    ignored_queue = queue;
}

// A draw on `encoder`: counted into the pass's record when it is the game's pass this thread encodes (and not made from
// a draw already counted). Returns whether it was, the hook then clearing `inside` after the driver's draw.
static inline BOOL count_draw(void *encoder, uint64_t vertices, BOOL indirect) {
    if (encoder != draw_state.encoder || draw_state.inside) return NO;
    uint32_t slot = draw_state.serial % RECORDS;
    atomic_fetch_add_explicit(&record_draws[slot], 1, memory_order_relaxed);
    if (indirect) atomic_fetch_add_explicit(&record_indirect[slot], 1, memory_order_relaxed);
    else atomic_fetch_add_explicit(&record_vertices[slot], vertices, memory_order_relaxed);
    draw_state.inside = 1;
    return YES;
}

// The draw calls MoltenVK makes (its binary's selectors; patches and mesh draws are not counted). Vertices: the vertex
// or index count times the instances; an indirect draw's are in a GPU buffer, so not known.
static void (*o_draw)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger);
static void (*o_draw_instanced)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger);
static void (*o_draw_base)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger);
static void (*o_draw_indirect)(__unsafe_unretained id, SEL, MTLPrimitiveType, __unsafe_unretained id<MTLBuffer>,
                               NSUInteger);
static void (*o_indexed)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType,
                         __unsafe_unretained id<MTLBuffer>, NSUInteger);
static void (*o_indexed_instanced)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType,
                                   __unsafe_unretained id<MTLBuffer>, NSUInteger, NSUInteger);
static void (*o_indexed_base)(__unsafe_unretained id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType,
                              __unsafe_unretained id<MTLBuffer>, NSUInteger, NSUInteger, NSInteger, NSUInteger);
static void (*o_indexed_indirect)(__unsafe_unretained id, SEL, MTLPrimitiveType, MTLIndexType,
                                  __unsafe_unretained id<MTLBuffer>, NSUInteger, __unsafe_unretained id<MTLBuffer>,
                                  NSUInteger);

static void h_draw(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, NSUInteger start, NSUInteger count) {
    BOOL counted = count_draw((__bridge void *)e, count, NO);
    o_draw(e, s, type, start, count);
    if (counted) draw_state.inside = 0;
}

static void h_draw_instanced(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, NSUInteger start,
                             NSUInteger count, NSUInteger instances) {
    BOOL counted = count_draw((__bridge void *)e, (uint64_t)count * instances, NO);
    o_draw_instanced(e, s, type, start, count, instances);
    if (counted) draw_state.inside = 0;
}

static void h_draw_base(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, NSUInteger start, NSUInteger count,
                        NSUInteger instances, NSUInteger baseInstance) {
    BOOL counted = count_draw((__bridge void *)e, (uint64_t)count * instances, NO);
    o_draw_base(e, s, type, start, count, instances, baseInstance);
    if (counted) draw_state.inside = 0;
}

static void h_draw_indirect(__unsafe_unretained id e, SEL s, MTLPrimitiveType type,
                            __unsafe_unretained id<MTLBuffer> buffer, NSUInteger offset) {
    BOOL counted = count_draw((__bridge void *)e, 0, YES);
    o_draw_indirect(e, s, type, buffer, offset);
    if (counted) draw_state.inside = 0;
}

static void h_indexed(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, NSUInteger count, MTLIndexType indexType,
                      __unsafe_unretained id<MTLBuffer> indices, NSUInteger offset) {
    BOOL counted = count_draw((__bridge void *)e, count, NO);
    o_indexed(e, s, type, count, indexType, indices, offset);
    if (counted) draw_state.inside = 0;
}

static void h_indexed_instanced(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, NSUInteger count,
                                MTLIndexType indexType, __unsafe_unretained id<MTLBuffer> indices, NSUInteger offset,
                                NSUInteger instances) {
    BOOL counted = count_draw((__bridge void *)e, (uint64_t)count * instances, NO);
    o_indexed_instanced(e, s, type, count, indexType, indices, offset, instances);
    if (counted) draw_state.inside = 0;
}

static void h_indexed_base(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, NSUInteger count,
                           MTLIndexType indexType, __unsafe_unretained id<MTLBuffer> indices, NSUInteger offset,
                           NSUInteger instances, NSInteger baseVertex, NSUInteger baseInstance) {
    BOOL counted = count_draw((__bridge void *)e, (uint64_t)count * instances, NO);
    o_indexed_base(e, s, type, count, indexType, indices, offset, instances, baseVertex, baseInstance);
    if (counted) draw_state.inside = 0;
}

static void h_indexed_indirect(__unsafe_unretained id e, SEL s, MTLPrimitiveType type, MTLIndexType indexType,
                               __unsafe_unretained id<MTLBuffer> indices, NSUInteger offset,
                               __unsafe_unretained id<MTLBuffer> buffer, NSUInteger bufferOffset) {
    BOOL counted = count_draw((__bridge void *)e, 0, YES);
    o_indexed_indirect(e, s, type, indexType, indices, offset, buffer, bufferOffset);
    if (counted) draw_state.inside = 0;
}

// `hook` for `selector` on `cls`, its current implementation kept in `original` first (a draw can come in on another
// thread as soon as it is in place).
static void hook_draw(Class cls, SEL selector, IMP hook, IMP *original) {
    Method method = class_getInstanceMethod(cls, selector);
    if (!method) return;
    *original = method_getImplementation(method);
    atomic_thread_fence(memory_order_release);
    if (!class_addMethod(cls, selector, hook, method_getTypeEncoding(method))) method_setImplementation(method, hook);
    draw_hooks++;
}

// The draw hooks, on the class of the first of the game's render encoders (once; only while passes are recorded).
static void install_draws(Class cls) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        hook_draw(cls, @selector(drawPrimitives:vertexStart:vertexCount:), (IMP)h_draw, (IMP *)&o_draw);
        hook_draw(cls, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:), (IMP)h_draw_instanced,
                  (IMP *)&o_draw_instanced);
        hook_draw(cls, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:), (IMP)h_draw_base,
                  (IMP *)&o_draw_base);
        hook_draw(cls, @selector(drawPrimitives:indirectBuffer:indirectBufferOffset:), (IMP)h_draw_indirect,
                  (IMP *)&o_draw_indirect);
        hook_draw(cls, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:),
                  (IMP)h_indexed, (IMP *)&o_indexed);
        hook_draw(cls, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:),
                  (IMP)h_indexed_instanced, (IMP *)&o_indexed_instanced);
        SEL base = @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:);
        hook_draw(cls, base, (IMP)h_indexed_base, (IMP *)&o_indexed_base);
        SEL indirect = @selector(drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:);
        hook_draw(cls, indirect, (IMP)h_indexed_indirect, (IMP *)&o_indexed_indirect);
        if (draw_hooks) atomic_store_explicit(&draw_class, (uintptr_t)(__bridge void *)cls, memory_order_release);
    });
}

// The game's render pass `serial` got `encoder`: its draws are counted when the encoder's class has the hooks.
static void watch_draws(id encoder, uint32_t serial) {
    Class cls = object_getClass(encoder);
    install_draws(cls);
    if ((uintptr_t)(__bridge void *)cls != atomic_load_explicit(&draw_class, memory_order_acquire)) return;
    os_unfair_lock_lock(&lock);
    if (records[serial % RECORDS].serial == serial) records[serial % RECORDS].counted = 1;
    os_unfair_lock_unlock(&lock);
    draw_state.serial = serial;
    draw_state.encoder = (__bridge void *)encoder;
}

static id hook_render(id buffer, SEL selector, MTLRenderPassDescriptor *descriptor) {
    draw_state.encoder = NULL;
    if (ours(buffer) || !descriptor) return original_render(buffer, selector, descriptor);
    PassKey key = render_key(descriptor);
    uint32_t serial;
    int32_t sample = record_pass(buffer, &key, 4, &serial);
    MTLRenderPassDescriptor *used = descriptor;
    if (sample >= 0) {
        @try {
            // A copy, so MoltenVK's descriptor is left as it was; in the first attachment slot nothing uses.
            MTLRenderPassDescriptor *timed = [descriptor copy];
            for (NSUInteger slot = 0; slot < 4; slot++) {
                MTLRenderPassSampleBufferAttachmentDescriptor *attachment = timed.sampleBufferAttachments[slot];
                if (attachment.sampleBuffer) continue;
                attachment.sampleBuffer = samples;
                attachment.startOfVertexSampleIndex = (NSUInteger)sample;
                attachment.endOfVertexSampleIndex = (NSUInteger)sample + 1;
                attachment.startOfFragmentSampleIndex = (NSUInteger)sample + 2;
                attachment.endOfFragmentSampleIndex = (NSUInteger)sample + 3;
                used = timed;
                break;
            }
        } @catch (NSException *exception) {
            untime(serial, [@"the render pass would not take them: " stringByAppendingString:exception.reason ?: exception.name]);
            used = descriptor;
        }
        if (used == descriptor) {
            os_unfair_lock_lock(&lock);
            if (records[serial % RECORDS].serial == serial) records[serial % RECORDS].sample = -1;
            os_unfair_lock_unlock(&lock);
        }
    }
    id encoder = original_render(buffer, selector, used);
    if (encoder) watch_draws(encoder, serial);
    return encoder;
}

// A blit or compute pass made through its descriptor, which carries the timestamps; nil (the caller then makes it as
// asked) when it is not timed or could not be.
static id timed_pass(id buffer, uint8_t kind, MTLDispatchType dispatch) {
    PassKey key;
    memset(&key, 0, sizeof(key));
    key.kind = kind;
    uint32_t serial;
    int32_t sample = record_pass(buffer, &key, 2, &serial);
    if (sample < 0) return nil;
    id encoder = nil;
    @try {
        in_hook = 1;
        if (kind == KindBlit) {
            MTLBlitPassDescriptor *pass = [MTLBlitPassDescriptor blitPassDescriptor];
            pass.sampleBufferAttachments[0].sampleBuffer = samples;
            pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = (NSUInteger)sample;
            pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = (NSUInteger)sample + 1;
            encoder = [(id<MTLCommandBuffer>)buffer blitCommandEncoderWithDescriptor:pass];
        } else {
            MTLComputePassDescriptor *pass = [MTLComputePassDescriptor computePassDescriptor];
            pass.dispatchType = dispatch;
            pass.sampleBufferAttachments[0].sampleBuffer = samples;
            pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = (NSUInteger)sample;
            pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = (NSUInteger)sample + 1;
            encoder = [(id<MTLCommandBuffer>)buffer computeCommandEncoderWithDescriptor:pass];
        }
    } @catch (NSException *exception) {
        encoder = nil;
        untime(serial, [NSString stringWithFormat:@"the %s pass would not take them: %@", KindNames[kind],
                                                  exception.reason ?: exception.name]);
    }
    in_hook = 0;
    if (!encoder) {
        os_unfair_lock_lock(&lock);
        if (records[serial % RECORDS].serial == serial) records[serial % RECORDS].sample = -1;
        os_unfair_lock_unlock(&lock);
    }
    return encoder;
}

// Recorded but not timed: a pass as asked, its record without samples.
static void record_untimed(id buffer, uint8_t kind) {
    PassKey key;
    memset(&key, 0, sizeof(key));
    key.kind = kind;
    uint32_t serial;
    record_pass(buffer, &key, 0, &serial);
}

static id hook_blit(id buffer, SEL selector) {
    draw_state.encoder = NULL;
    if (ours(buffer)) return original_blit(buffer, selector);
    if (can_time()) {
        id encoder = timed_pass(buffer, KindBlit, MTLDispatchTypeSerial);
        return encoder ?: original_blit(buffer, selector);
    }
    record_untimed(buffer, KindBlit);
    return original_blit(buffer, selector);
}

static id hook_compute(id buffer, SEL selector) {
    draw_state.encoder = NULL;
    if (ours(buffer)) return original_compute(buffer, selector);
    if (can_time()) {
        id encoder = timed_pass(buffer, KindCompute, MTLDispatchTypeSerial);
        return encoder ?: original_compute(buffer, selector);
    }
    record_untimed(buffer, KindCompute);
    return original_compute(buffer, selector);
}

static id hook_compute_type(id buffer, SEL selector, MTLDispatchType type) {
    draw_state.encoder = NULL;
    if (ours(buffer)) return original_compute_type(buffer, selector, type);
    if (can_time()) {
        id encoder = timed_pass(buffer, KindCompute, type);
        return encoder ?: original_compute_type(buffer, selector, type);
    }
    record_untimed(buffer, KindCompute);
    return original_compute_type(buffer, selector, type);
}

// `replacement` for `selector` on `cls` (added to it when only inherited, so other classes keep theirs); the
// implementation it replaces, or NULL when there is none.
static IMP swap(Class cls, SEL selector, IMP replacement) {
    Method method = class_getInstanceMethod(cls, selector);
    if (!method) return NULL;
    IMP original = method_getImplementation(method);
    if (!class_addMethod(cls, selector, replacement, method_getTypeEncoding(method)))
        method_setImplementation(method, replacement);
    return original;
}

// Under lock: a new pair of the host's and the GPU's clocks.
static void calibrate(void) {
    MTLTimestamp cpu = 0, gpu = 0;
    double host = CACurrentMediaTime();
    [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
    if (calibrated_tick && gpu > calibrated_tick && host > calibrated_host + 0.5)
        seconds_per_tick = (host - calibrated_host) / (double)(gpu - calibrated_tick);
    calibrated_host = host;
    calibrated_tick = gpu;
}

void GPUPassesInstall(id<MTLCommandQueue> queue) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        app_queue = queue;
        device = queue.device;
        @try {
            if (![device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
                unavailable = @"this GPU samples no timestamps at stage boundaries";
            } else {
                id<MTLCounterSet> set = nil;
                for (id<MTLCounterSet> each in device.counterSets)
                    if ([each.name isEqualToString:MTLCommonCounterSetTimestamp]) set = each;
                if (!set) unavailable = @"this GPU has no timestamp counters";
                for (NSUInteger count = 8192; set && count >= 1024 && !samples; count /= 2) {
                    MTLCounterSampleBufferDescriptor *d = [MTLCounterSampleBufferDescriptor new];
                    d.counterSet = set;
                    d.storageMode = MTLStorageModeShared;
                    d.sampleCount = count;
                    d.label = @"pass timer";
                    NSError *error = nil;
                    samples = [device newCounterSampleBufferWithDescriptor:d error:&error];
                    if (samples) sample_count = count;
                    else unavailable = [@"no sample buffer: " stringByAppendingString:error.localizedDescription ?: @"?"];
                }
                if (samples) unavailable = nil;
            }
        } @catch (NSException *exception) {
            samples = nil;
            unavailable = [@"the sample buffer failed: " stringByAppendingString:exception.reason ?: exception.name];
        }
        if (samples) calibrate();
        Class cls = object_getClass([queue commandBuffer]);
        original_render = (id (*)(id, SEL, MTLRenderPassDescriptor *))swap(cls, @selector(renderCommandEncoderWithDescriptor:),
                                                                           (IMP)hook_render);
        original_blit = (id (*)(id, SEL))swap(cls, @selector(blitCommandEncoder), (IMP)hook_blit);
        original_compute = (id (*)(id, SEL))swap(cls, @selector(computeCommandEncoder), (IMP)hook_compute);
        original_compute_type = (id (*)(id, SEL, MTLDispatchType))swap(cls, @selector(computeCommandEncoderWithDispatchType:),
                                                                       (IMP)hook_compute_type);
    });
}

static BOOL valid_tick(uint64_t tick, double from, double to) {
    if (!tick || tick == MTLCounterErrorValue || seconds_per_tick <= 0) return NO;
    double host = calibrated_host + ((double)tick - (double)calibrated_tick) * seconds_per_tick;
    return host >= from - 0.002 && host <= to + 0.002;  // within its command buffer's time on the GPU
}

// Why a pass's start and end timestamps are refused (Reject...), or -1 when they are good.
static int refused(uint64_t start, uint64_t end, double from, double to) {
    if (!start || !end || start == MTLCounterErrorValue || end == MTLCounterErrorValue) return RejectNone;
    if (!valid_tick(start, from, to) || !valid_tick(end, from, to)) return RejectOutside;
    return end < start ? RejectReversed : -1;
}

// A finished command buffer of the game's: its passes' times and its own, into this window's totals.
static void settle(id<MTLCommandBuffer> done, NSData *list) {
    if (done.status != MTLCommandBufferStatusCompleted) return;
    double from = done.GPUStartTime, to = done.GPUEndTime;
    const uint32_t *serials = list.bytes;
    NSUInteger count = list.length / sizeof(uint32_t);
    if (!count) return;
    // The timestamps first, outside the lock (the record is copied under it).
    enum { Chunk = 64 };
    uint64_t ticks[Chunk][4];
    PassRecord copies[Chunk];
    for (NSUInteger base = 0; base < count; base += Chunk) {
        NSUInteger n = MIN((NSUInteger)Chunk, count - base);
        os_unfair_lock_lock(&lock);
        id<MTLCounterSampleBuffer> buffer = samples;
        for (NSUInteger i = 0; i < n; i++) copies[i] = records[serials[base + i] % RECORDS];
        os_unfair_lock_unlock(&lock);
        for (NSUInteger i = 0; i < n; i++) {
            memset(ticks[i], 0, sizeof(ticks[i]));
            if (copies[i].serial != serials[base + i] || copies[i].sample < 0 || !buffer) continue;
            NSUInteger wanted = copies[i].kind == KindRender ? 4 : 2;
            NSData *data = [buffer resolveCounterRange:NSMakeRange((NSUInteger)copies[i].sample, wanted)];
            if (data.length < wanted * sizeof(MTLCounterResultTimestamp)) continue;
            const MTLCounterResultTimestamp *result = data.bytes;
            for (NSUInteger k = 0; k < wanted; k++) ticks[i][k] = result[k].timestamp;
        }
        os_unfair_lock_lock(&lock);
        for (NSUInteger i = 0; i < n; i++) {
            uint32_t serial = serials[base + i], slot = serial % RECORDS;
            if (copies[i].serial != serial || records[slot].serial != serial) {
                lost_records++;
                continue;
            }
            PassClass *c = &classes[copies[i].cls];
            c->passes++;
            c->pixels += (uint64_t)c->key.width * c->key.height;
            uint32_t draws = 0;
            if (copies[i].counted) {
                draws = atomic_load_explicit(&record_draws[slot], memory_order_relaxed);
                c->counted++;
                c->draws += draws;
                c->indirect += atomic_load_explicit(&record_indirect[slot], memory_order_relaxed);
                c->vertices += atomic_load_explicit(&record_vertices[slot], memory_order_relaxed);
                if (!draws) c->empty++;
            }
            unsigned kind = copies[i].kind < Kinds ? copies[i].kind : KindRender;
            if (copies[i].sample < 0) {
                untimed[kind]++;
                continue;
            }
            uint64_t *t = ticks[i];
            uint64_t span = 0, vertex = 0, fragment = 0;
            int reason;
            if (copies[i].kind == KindRender) {
                int rv = refused(t[0], t[1], from, to), rf = refused(t[2], t[3], from, to);
                BOOL v = rv < 0, f = rf < 0;
                if (v) vertex = t[1] - t[0];
                if (f) fragment = t[3] - t[2];
                uint64_t start = v && f ? MIN(t[0], t[2]) : v ? t[0] : t[2], end = v && f ? MAX(t[1], t[3]) : v ? t[1] : t[3];
                if (v || f) span = end - start;
                reason = v || f ? -1 : MAX(rv, rf);
            } else {
                reason = refused(t[0], t[1], from, to);
                if (reason < 0) span = t[1] - t[0];
            }
            if (reason >= 0) {
                // A pass that drew nothing runs no vertex or fragment work to time.
                if (copies[i].counted && !draws) empty_untimed++;
                else rejected[kind][reason]++;
                continue;
            }
            c->timed++;
            c->timedDraws += draws;
            c->span += span;
            c->vertex += vertex;
            c->fragment += fragment;
        }
        os_unfair_lock_unlock(&lock);
    }
    // The buffer's own time, by the passes it holds (in order; FNV-1a of their classes).
    uint64_t hash = 1469598103934665603ull;
    uint16_t first[BUFFER_SHOWN] = {0};
    uint32_t passes = 0;
    os_unfair_lock_lock(&lock);
    for (NSUInteger i = 0; i < count; i++) {
        const PassRecord *r = &records[serials[i] % RECORDS];
        uint16_t cls = r->serial == serials[i] ? r->cls : CLASSES - 1;
        if (passes < BUFFER_SHOWN) first[passes] = cls;
        passes++;
        hash = (hash ^ cls) * 1099511628211ull;
    }
    // The last slot is kept for the kinds beyond the others' (hash 0: "other", listing no passes).
    unsigned k = 0;
    while (k < buffer_kind_count && buffer_kinds[k].hash != hash) k++;
    if (k == buffer_kind_count) {
        if (buffer_kind_count < BUFFER_KINDS - 1) {
            buffer_kinds[k] = (BufferKind){.hash = hash, .passes = passes};
            memcpy(buffer_kinds[k].first, first, sizeof(first));
            buffer_kind_count++;
        } else {
            k = BUFFER_KINDS - 1;
        }
    }
    buffer_kinds[k].count++;
    if (to > from) buffer_kinds[k].ns += (uint64_t)((to - from) * 1e9);
    os_unfair_lock_unlock(&lock);
}

void GPUPassesCommit(id<MTLCommandBuffer> buffer) {
    if (!atomic_load_explicit(&active, memory_order_relaxed)) return;
    NSData *list = objc_getAssociatedObject(buffer, &list_key);
    if (!list.length) return;  // the app's, or one without passes
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        settle(done, list);
    }];
}

static const char *format_name(unsigned format) {
    switch (format) {
    case MTLPixelFormatInvalid: return "none";
    case MTLPixelFormatR8Unorm: return "r8";
    case MTLPixelFormatR16Float: return "r16f";
    case MTLPixelFormatRG8Unorm: return "rg8";
    case MTLPixelFormatR32Float: return "r32f";
    case MTLPixelFormatRG16Float: return "rg16f";
    case MTLPixelFormatRGBA8Unorm: return "rgba8";
    case MTLPixelFormatRGBA8Unorm_sRGB: return "rgba8srgb";
    case MTLPixelFormatBGRA8Unorm: return "bgra8";
    case MTLPixelFormatBGRA8Unorm_sRGB: return "bgra8srgb";
    case MTLPixelFormatRGB10A2Unorm: return "rgb10a2";
    case MTLPixelFormatRG11B10Float: return "rg11b10f";
    case MTLPixelFormatRG32Float: return "rg32f";
    case MTLPixelFormatRGBA16Unorm: return "rgba16";
    case MTLPixelFormatRGBA16Float: return "rgba16f";
    case MTLPixelFormatRGBA32Float: return "rgba32f";
    case MTLPixelFormatDepth16Unorm: return "d16";
    case MTLPixelFormatDepth32Float: return "d32f";
    case MTLPixelFormatStencil8: return "s8";
    case MTLPixelFormatDepth32Float_Stencil8: return "d32fs8";
    default: return NULL;
    }
}

static NSString *format_text(unsigned format) {
    const char *name = format_name(format);
    return name ? @(name) : [NSString stringWithFormat:@"fmt%u", format];
}

// "#3 render 1310x602 3c rgba16f L0C3S3 d32f C/S": colour attachments, the first's format, how many loaded, cleared and
// stored; the depth's format, load (L, C or -) and store (S or -).
static NSString *describe(unsigned index, const PassKey *k) {
    if (k->kind == KindOther) return [NSString stringWithFormat:@"#%u other", index];
    if (k->kind != KindRender) return [NSString stringWithFormat:@"#%u %s", index, KindNames[k->kind]];
    NSMutableString *text = [NSMutableString stringWithFormat:@"#%u render %ux%u", index, k->width, k->height];
    if (k->colors)
        [text appendFormat:@" %uc %@ L%uC%uS%u", k->colors, format_text(k->format), k->loaded, k->cleared, k->stored];
    if (k->depthFormat)
        [text appendFormat:@" %@ %c/%c", format_text(k->depthFormat), "-LC"[k->depthLoad % 3], k->depthStore ? 'S' : '-'];
    if (k->samples > 1) [text appendFormat:@" msaa%u", k->samples];
    return text;
}

NSString *GPUPassesReport(double seconds, uint64_t frames, BOOL allow) {
    PassClass window[CLASSES];
    BufferKind kinds[BUFFER_KINDS];
    unsigned classesUsed;
    uint64_t lost, refusedBy[Kinds][Rejects], emptyUntimed, notTimed[Kinds];
    double tick;
    os_unfair_lock_lock(&lock);
    if (samples) calibrate();
    tick = seconds_per_tick;
    classesUsed = class_count;
    memcpy(window, classes, sizeof(window));
    for (unsigned i = 0; i < class_count; i++) {
        PassKey key = classes[i].key;
        memset(&classes[i], 0, sizeof(classes[i]));
        classes[i].key = key;
    }
    memcpy(kinds, buffer_kinds, sizeof(kinds));
    buffer_kind_count = 0;
    memset(buffer_kinds, 0, sizeof(buffer_kinds));
    lost = lost_records, emptyUntimed = empty_untimed;
    memcpy(refusedBy, rejected, sizeof(refusedBy));
    memcpy(notTimed, untimed, sizeof(notTimed));
    lost_records = empty_untimed = 0;
    memset(rejected, 0, sizeof(rejected));
    memset(untimed, 0, sizeof(untimed));
    NSString *why = unavailable;
    BOOL hadSamples = samples && !atomic_load(&broken);
    os_unfair_lock_unlock(&lock);
    BOOL wasActive = atomic_exchange(&active, allow);
    BOOL wasTiming = atomic_load(&timing);
    atomic_store(&timing, allow && hadSamples && !wasTiming);  // every other window
    if (!wasActive || !frames || seconds <= 0) return nil;
    uint64_t total = 0;
    for (unsigned i = 0; i < classesUsed; i++) total += window[i].passes;
    if (!total) return nil;

    double f = (double)frames, ms = tick * 1e3 / f;  // GPU ticks to ms a game frame
    uint64_t kindPasses[Kinds] = {0}, kindSpan[Kinds] = {0}, kindVertex[Kinds] = {0}, kindFragment[Kinds] = {0};
    uint64_t counted = 0, empty = 0, draws = 0, indirect = 0, vertices = 0;
    for (unsigned i = 0; i < classesUsed; i++) {
        unsigned kind = window[i].key.kind < Kinds ? window[i].key.kind : KindRender;
        kindPasses[kind] += window[i].passes;
        kindSpan[kind] += window[i].span;
        kindVertex[kind] += window[i].vertex;
        kindFragment[kind] += window[i].fragment;
        counted += window[i].counted, empty += window[i].empty, draws += window[i].draws;
        indirect += window[i].indirect, vertices += window[i].vertices;
    }
    NSMutableString *line = [NSMutableString stringWithFormat:@"GPU passes, %.0f s, %llu game frames, ", seconds,
                                                              (unsigned long long)frames];
    if (wasTiming)
        [line appendFormat:@"timed (every other window), a GPU tick %.3f ns; per game frame:", tick * 1e9];
    else if (hadSamples || !why)
        [line appendString:@"not timed (every other window: the timing's own cost shows against the timed ones); per game "
                           @"frame:"];
    else
        [line appendFormat:@"not timed: %@; per game frame:", why];
    // A render pass's cost is its vertex and its fragment time: its span from first to last timestamp also takes in the
    // other passes the GPU runs at the same time.
    for (unsigned k = 0; k < Kinds; k++) {
        if (!kindPasses[k]) continue;
        [line appendFormat:@" %s %.1f", KindNames[k], kindPasses[k] / f];
        if (wasTiming) {
            if (k == KindRender)
                [line appendFormat:@" (vertex %.2f + fragment %.2f = %.2f ms", kindVertex[k] * ms, kindFragment[k] * ms,
                                   (kindVertex[k] + kindFragment[k]) * ms];
            else
                [line appendFormat:@" (%.2f ms", kindSpan[k] * ms];
            [line appendFormat:@"%@)", notTimed[k] ? [NSString stringWithFormat:@", %.1f not timed", notTimed[k] / f] : @""];
        }
        [line appendString:@","];
    }
    uintptr_t hooked = atomic_load_explicit(&draw_class, memory_order_acquire);
    if (hooked)
        [line appendFormat:@" draws (%u of 8 draw calls hooked on %s): %.0f a frame, %.1fk vertices, %.1f indirect, in %.1f "
                           @"render passes counted (%.1f not), %.1f of them drew nothing,",
                           draw_hooks, class_getName((__bridge Class)(void *)hooked), draws / f, vertices / f / 1e3,
                           indirect / f, counted / f, kindPasses[KindRender] > counted ? (kindPasses[KindRender] - counted) / f : 0.0,
                           empty / f];
    if (wasTiming) {
        if (lost) [line appendFormat:@" %llu passes lost,", (unsigned long long)lost];
        uint64_t anyRefused = 0;
        for (unsigned k = 0; k < Kinds; k++)
            for (unsigned r = 0; r < Rejects; r++) anyRefused += refusedBy[k][r];
        if (anyRefused) {
            [line appendString:@" timestamps refused a frame (none read / outside the command buffer / reversed):"];
            for (unsigned k = 0; k < Kinds; k++)
                if (refusedBy[k][RejectNone] + refusedBy[k][RejectOutside] + refusedBy[k][RejectReversed])
                    [line appendFormat:@" %s %.1f/%.1f/%.1f", KindNames[k], refusedBy[k][RejectNone] / f,
                                       refusedBy[k][RejectOutside] / f, refusedBy[k][RejectReversed] / f];
            [line appendString:@","];
        }
        if (emptyUntimed)
            [line appendFormat:@" %.1f render passes a frame without timestamps drew nothing,", emptyUntimed / f];
    }
    // The kinds of pass, the costliest first (timed) or the most pixels first.
    uint64_t sortKey[CLASSES];
    for (unsigned i = 0; i < classesUsed; i++)
        sortKey[i] = !wasTiming ? window[i].pixels
                     : window[i].key.kind == KindRender ? window[i].vertex + window[i].fragment : window[i].span;
    unsigned order[CLASSES];
    for (unsigned i = 0; i < classesUsed; i++) order[i] = i;
    for (unsigned i = 1; i < classesUsed; i++) {
        unsigned x = order[i], j = i;
        while (j > 0 && sortKey[order[j - 1]] < sortKey[x]) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = x;
    }
    [line appendString:@" by kind of pass:"];
    unsigned shown = 0;
    for (unsigned i = 0; i < classesUsed && shown < TOP_CLASSES; i++) {
        const PassClass *c = &window[order[i]];
        if (!c->passes) continue;
        [line appendFormat:@"%@ %@ %.2f a frame", shown ? @";" : @"", describe(order[i], &c->key), c->passes / f];
        if (c->counted) {
            [line appendFormat:@", %.0f draws, %.1fk vertices", c->draws / f, c->vertices / f / 1e3];
            if (c->indirect) [line appendFormat:@", %.0f indirect", c->indirect / f];
            if (c->empty) [line appendFormat:@", %.2f drew nothing", c->empty / f];
        }
        if (wasTiming && c->timed) {
            if (c->key.kind == KindRender) {
                [line appendFormat:@"; vertex %.2f + fragment %.2f ms", c->vertex * ms, c->fragment * ms];
                if (c->timedDraws)
                    [line appendFormat:@", %.1f us a draw", (c->vertex + c->fragment) * tick * 1e6 / c->timedDraws];
            } else {
                [line appendFormat:@"; %.2f ms", c->span * ms];
            }
            if (c->timed < c->passes) [line appendFormat:@" (%.2f a frame timed)", c->timed / f];
        }
        shown++;
    }
    // The command buffers, the costliest first: their GPU time and the passes they hold, in order.
    uint64_t buffersCount = 0, buffersNs = 0;
    for (unsigned i = 0; i < BUFFER_KINDS; i++) buffersCount += kinds[i].count, buffersNs += kinds[i].ns;
    [line appendFormat:@"; command buffers %.1f a frame, %.2f ms on the GPU (overlaps counted twice):", buffersCount / f,
                       buffersNs / 1e6 / f];
    for (unsigned n = 0; n < TOP_BUFFERS; n++) {
        unsigned best = BUFFER_KINDS;
        for (unsigned i = 0; i < BUFFER_KINDS; i++)
            if (kinds[i].count && (best == BUFFER_KINDS || kinds[i].ns > kinds[best].ns)) best = i;
        if (best == BUFFER_KINDS) break;
        BufferKind *b = &kinds[best];
        if (!b->hash) {
            [line appendFormat:@"%@ %.2f ms in %.2f a frame of other kinds", n ? @";" : @"", b->ns / 1e6 / f, b->count / f];
            b->count = 0;
            continue;
        }
        [line appendFormat:@"%@ %.2f ms in %.2f a frame of %u passes [", n ? @";" : @"", b->ns / 1e6 / f, b->count / f,
                           b->passes];
        unsigned listed = MIN(b->passes, (uint32_t)BUFFER_SHOWN);
        for (unsigned i = 0; i < listed;) {
            unsigned j = i;
            while (j < listed && b->first[j] == b->first[i]) j++;
            [line appendFormat:@"%@#%u%@", i ? @" " : @"", b->first[i], j - i > 1 ? [NSString stringWithFormat:@"x%u", j - i] : @""];
            i = j;
        }
        [line appendFormat:@"%@]", b->passes > listed ? @" ..." : @""];
        b->count = 0;
    }
    return line;
}
