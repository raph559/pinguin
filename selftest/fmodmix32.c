// For tests/test_native_x86.py: FMOD Ex's software mixer as Tomb Raider ships it (libfmodex.so, i386, x87 code only),
// with no sound device: FMOD_OUTPUTTYPE_WAVWRITER_NRT mixes one block at each FMOD_System_Update into a WAV file. 48
// voices of looped sounds at their own rates and volumes, 32 of them in 3D around a listener that turns, through
// reverb, low-pass and echo on the master. After one second of audio to warm up, it times the rest and prints how many
// milliseconds of audio it mixed, the CPU time that took and a checksum of the whole mix:
//     fmodmix32 libfmodex.so out.wav [seconds]
// It links to the Steam runtime's i386 libc, without i386 headers. Tomb Raider's mixer thread took a whole core on the
// phone, all of it in FEX's x87 helpers.
typedef __SIZE_TYPE__ size_t;
struct timespec32 { long sec, nsec; };
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
extern int open(const char *, int, ...);
extern long read(int, void *, size_t);
extern long write(int, const void *, size_t);
extern int close(int);
extern int clock_gettime(int, struct timespec32 *);
extern int atoi(const char *);
extern void *malloc(size_t);

enum { RTLD_NOW = 2, O_RDONLY = 0, O_WRONLY = 1, O_CREAT = 0100, O_TRUNC = 01000, CLOCK_PROCESS_CPUTIME_ID = 2 };
// FMOD Ex 4.34 (fmod.h): the DSP types are numbered as in that version, which Tomb Raider ships.
enum {
    FMOD_OUTPUTTYPE_WAVWRITER_NRT = 5, FMOD_SOUND_FORMAT_PCM16 = 2, FMOD_DSP_RESAMPLER_LINEAR = 1,
    FMOD_LOOP_NORMAL = 0x2, FMOD_2D = 0x8, FMOD_3D = 0x10, FMOD_SOFTWARE = 0x40, FMOD_CREATESAMPLE = 0x100,
    FMOD_CHANNEL_FREE = -1, FMOD_DSP_TYPE_LOWPASS = 3, FMOD_DSP_TYPE_ECHO = 6, FMOD_DSP_TYPE_SFXREVERB = 18,
};
typedef struct { float x, y, z; } vec;
// Prototypes as fmod.h gives them: floats go as floats, which calls without prototypes would make doubles.
static int (*System_Create)(void **), (*System_GetVersion)(void *, unsigned *), (*System_SetOutput)(void *, int),
    (*System_SetSoftwareFormat)(void *, int, int, int, int, int), (*System_SetDSPBufferSize)(void *, unsigned, int),
    (*System_Init)(void *, int, unsigned, void *), (*System_Set3DSettings)(void *, float, float, float),
    (*System_CreateSound)(void *, const char *, unsigned, void *, void **),
    (*System_PlaySound)(void *, int, void *, int, void **), (*System_CreateDSPByType)(void *, int, void **),
    (*System_AddDSP)(void *, void *, void **),
    (*System_Set3DListenerAttributes)(void *, int, const vec *, const vec *, const vec *, const vec *),
    (*System_Update)(void *), (*System_Release)(void *), (*Channel_SetFrequency)(void *, float),
    (*Channel_SetVolume)(void *, float), (*Channel_SetPan)(void *, float),
    (*Channel_Set3DAttributes)(void *, const vec *, const vec *), (*Channel_SetPaused)(void *, int),
    (*DSP_GetInfo)(void *, char *, unsigned *, int *, int *, int *);

static int failed;
static void check(const char *what, int result) {
    if (result) {
        printf("fmodmix32: %s failed: FMOD error %d\n", what, result);
        failed = 1;
    }
}

static unsigned seed = 12345;
static int noise(void) {
    seed = seed * 1103515245u + 12345u;
    return (int)(seed >> 16) - 32768;
}

// A WAV file of 16-bit samples: triangles at two rates and some noise, the same each run.
static int write_wav(const char *path, unsigned rate, unsigned channels, unsigned frames) {
    unsigned bytes = frames * channels * 2;
    unsigned char *data = malloc(44 + bytes);
    static const unsigned char head[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                                           16, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 'd', 'a',
                                           't', 'a', 0, 0, 0, 0};
    for (int i = 0; i < 44; i++) data[i] = head[i];
    unsigned riff = 36 + bytes, block = channels * 2, per_second = rate * block;
    for (int i = 0; i < 4; i++) {
        data[4 + i] = (unsigned char)(riff >> (8 * i));
        data[24 + i] = (unsigned char)(rate >> (8 * i));
        data[28 + i] = (unsigned char)(per_second >> (8 * i));
        data[40 + i] = (unsigned char)(bytes >> (8 * i));
    }
    data[22] = (unsigned char)channels;
    data[32] = (unsigned char)block;
    short *pcm = (short *)(data + 44);
    for (unsigned f = 0; f < frames; f++)
        for (unsigned c = 0; c < channels; c++) {
            int a = (int)((f * (7 + c)) % 200) - 100, b = (int)((f * 3) % 64) - 32;
            pcm[f * channels + c] = (short)(a * 180 + b * 300 + noise() / 16);
        }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, data, 44 + bytes) == (long)(44 + bytes);
    if (fd >= 0) close(fd);
    return ok;
}

// Microseconds of CPU the process used, in 32 bits (no 64-bit division without libgcc).
static unsigned cpu_us(void) {
    struct timespec32 t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (unsigned)t.sec * 1000000u + (unsigned)t.nsec / 1000u;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        printf("usage: fmodmix32 libfmodex.so out.wav [seconds]\n");
        return 2;
    }
    int seconds = argc > 3 ? atoi(argv[3]) : 4;
    void *lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) {
        printf("fmodmix32: no %s: %s\n", argv[1], dlerror());
        return 3;
    }
    struct { void *slot; const char *name; } names[] = {
        {&System_Create, "FMOD_System_Create"}, {&System_GetVersion, "FMOD_System_GetVersion"},
        {&System_SetOutput, "FMOD_System_SetOutput"}, {&System_SetSoftwareFormat, "FMOD_System_SetSoftwareFormat"},
        {&System_SetDSPBufferSize, "FMOD_System_SetDSPBufferSize"}, {&System_Init, "FMOD_System_Init"},
        {&System_Set3DSettings, "FMOD_System_Set3DSettings"}, {&System_CreateSound, "FMOD_System_CreateSound"},
        {&System_PlaySound, "FMOD_System_PlaySound"}, {&System_CreateDSPByType, "FMOD_System_CreateDSPByType"},
        {&System_AddDSP, "FMOD_System_AddDSP"}, {&System_Set3DListenerAttributes, "FMOD_System_Set3DListenerAttributes"},
        {&System_Update, "FMOD_System_Update"}, {&System_Release, "FMOD_System_Release"},
        {&Channel_SetFrequency, "FMOD_Channel_SetFrequency"}, {&Channel_SetVolume, "FMOD_Channel_SetVolume"},
        {&Channel_SetPan, "FMOD_Channel_SetPan"}, {&Channel_Set3DAttributes, "FMOD_Channel_Set3DAttributes"},
        {&Channel_SetPaused, "FMOD_Channel_SetPaused"}, {&DSP_GetInfo, "FMOD_DSP_GetInfo"}};
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!(*(void **)names[i].slot = dlsym(lib, names[i].name))) {
            printf("fmodmix32: no %s\n", names[i].name);
            return 3;
        }
    if (!write_wav("/tmp/fmodmix32-mono.wav", 22050, 1, 16537) || !write_wav("/tmp/fmodmix32-stereo.wav", 44100, 2, 88200)) {
        printf("fmodmix32: cannot write its sounds in /tmp\n");
        return 4;
    }

    void *sys = 0, *mono = 0, *stereo = 0;
    unsigned version = 0;
    check("System_Create", System_Create(&sys));
    if (failed) return 5;
    check("GetVersion", System_GetVersion(sys, &version));
    check("SetOutput", System_SetOutput(sys, FMOD_OUTPUTTYPE_WAVWRITER_NRT));
    check("SetSoftwareFormat", System_SetSoftwareFormat(sys, 48000, FMOD_SOUND_FORMAT_PCM16, 2, 0, FMOD_DSP_RESAMPLER_LINEAR));
    check("SetDSPBufferSize", System_SetDSPBufferSize(sys, 1024, 4));
    check("Init", System_Init(sys, 64, 0, argv[2]));
    check("Set3DSettings", System_Set3DSettings(sys, 1.0f, 1.0f, 1.0f));
    check("CreateSound mono", System_CreateSound(sys, "/tmp/fmodmix32-mono.wav",
                                                 FMOD_SOFTWARE | FMOD_3D | FMOD_LOOP_NORMAL | FMOD_CREATESAMPLE, 0, &mono));
    check("CreateSound stereo", System_CreateSound(sys, "/tmp/fmodmix32-stereo.wav",
                                                   FMOD_SOFTWARE | FMOD_2D | FMOD_LOOP_NORMAL | FMOD_CREATESAMPLE, 0, &stereo));
    if (failed) return 5;
    printf("fmodmix32: FMOD Ex %x.%02x.%02x\n", version >> 16, (version >> 8) & 0xff, version & 0xff);

    enum { VOICES3D = 32, VOICES2D = 16 };
    for (int i = 0; i < VOICES3D + VOICES2D; i++) {
        void *channel = 0;
        int in3d = i < VOICES3D;
        check("PlaySound", System_PlaySound(sys, FMOD_CHANNEL_FREE, in3d ? mono : stereo, 1, &channel));
        if (failed) return 5;
        check("SetFrequency", Channel_SetFrequency(channel, (in3d ? 22050.0f : 44100.0f) * (0.6f + 0.025f * (float)i)));
        check("SetVolume", Channel_SetVolume(channel, 0.15f + 0.01f * (float)(i % 16)));
        if (in3d) {
            float angle = 0.19635f * (float)i, radius = 2.0f + (float)(i % 8);
            // cos and sin without libm, to a few digits: enough for positions around the listener.
            float c = 1.0f - angle * angle / 2 + angle * angle * angle * angle / 24, s = angle - angle * angle * angle / 6;
            while (c > 1.0f || c < -1.0f || s > 1.0f || s < -1.0f) c *= 0.5f, s *= 0.5f;
            vec pos = {radius * c, 0.5f * (float)(i % 3), radius * s}, vel = {0.3f * s, 0, -0.3f * c};
            check("Set3DAttributes", Channel_Set3DAttributes(channel, &pos, &vel));
        } else {
            check("SetPan", Channel_SetPan(channel, -1.0f + 0.125f * (float)(i - VOICES3D)));
        }
        check("SetPaused", Channel_SetPaused(channel, 0));
    }
    int types[] = {FMOD_DSP_TYPE_SFXREVERB, FMOD_DSP_TYPE_LOWPASS, FMOD_DSP_TYPE_ECHO};
    for (int i = 0; i < 3; i++) {
        void *dsp = 0, *connection = 0;
        char name[32] = {0};
        unsigned dsp_version;
        int channels, width, height;
        check("CreateDSPByType", System_CreateDSPByType(sys, types[i], &dsp));
        if (failed) return 5;
        check("DSP_GetInfo", DSP_GetInfo(dsp, name, &dsp_version, &channels, &width, &height));
        check("AddDSP", System_AddDSP(sys, dsp, &connection));
        printf("fmodmix32: master effect %d: %s\n", i, name);
    }
    if (failed) return 5;

    // One block of 1024 frames at each update; the first second warms FEX's code up and is not timed.
    int warm = 48000 / 1024, blocks = seconds * 48000 / 1024;
    unsigned started = 0;
    vec at = {0, 0, 0}, still = {0, 0, 0}, up = {0, 1, 0};
    for (int b = 0; b < warm + blocks; b++) {
        if (b == warm) started = cpu_us();
        float t = 0.01f * (float)b;
        vec forward = {t - t * t * t / 6, 0, 1.0f - t * t / 2};
        if (forward.z < 0.2f) forward.z = 0.2f;
        check("Set3DListenerAttributes", System_Set3DListenerAttributes(sys, 0, &at, &still, &forward, &up));
        check("Update", System_Update(sys));
        if (failed) return 6;
    }
    unsigned spent = cpu_us() - started;
    check("Release", System_Release(sys));

    // The whole mix, warm-up included: its WAV data's FNV-1a.
    int fd = open(argv[2], O_RDONLY);
    if (fd < 0) {
        printf("fmodmix32: FMOD wrote no %s\n", argv[2]);
        return 7;
    }
    static unsigned char buffer[65536];
    unsigned sum = 2166136261u, total = 0;
    long got;
    while ((got = read(fd, buffer, sizeof(buffer))) > 0) {
        for (long i = total < 44 ? 44 - total : 0; i < got; i++) sum = (sum ^ buffer[i]) * 16777619u;
        total += (unsigned)got;
    }
    close(fd);
    unsigned mixed_ms = (unsigned)blocks * 1024u / 48u, cpu_ms = spent / 1000u;
    printf("fmodmix32: %d voices, %u ms of audio in %u ms (%u%% of a core), %u bytes written, sum 0x%08x\n",
           VOICES3D + VOICES2D, mixed_ms, cpu_ms, mixed_ms ? cpu_ms * 100 / mixed_ms : 0, total, sum);
    return failed;
}

// What crt1.o does for a program linked without it (glibc's sysdeps/i386/start.S, position dependent).
__asm__(".globl _start\n"
        "_start:\n"
        "  xorl %ebp, %ebp\n"
        "  popl %esi\n"
        "  movl %esp, %ecx\n"
        "  andl $-16, %esp\n"
        "  pushl %eax\n"
        "  pushl %esp\n"
        "  pushl %edx\n"
        "  pushl $0\n"
        "  pushl $0\n"
        "  pushl %ecx\n"
        "  pushl %esi\n"
        "  pushl $main\n"
        "  call __libc_start_main\n"
        "  hlt\n");
