/* SPDX-License-Identifier: MIT
 * Checks the simulated speakers and microphone of drivers/experimental/mt6893/mt6893_audio.cpp through CoreAudio, inside macOS:
 *
 *   mt6893-audio-check list     every audio device with its streams, volume and the defaults
 *   mt6893-audio-check record [frames]   2 s from the microphone must be the 480 Hz sine of mt6893_audio_policy.hpp
 *   mt6893-audio-check play [frames [volume 0..1]]     2 s of up to four times full scale must stay at the volume's gain. The driver keeps
 *                                        its highest peak: lower volumes first
 *
 * frames: the size of CoreAudio's buffer.
 * Exit status: 0 good, 1 failed, 2 bad usage. "play" is loud on anything but the simulation, so it refuses to run
 * unless the kernel was started with malum_audio_sim=1. */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum { kRate = 48000, kSeconds = 2, kFrames = kRate * kSeconds };
static Float32 g_volume = 1;

static float g_heard[kFrames];
static UInt32 g_filled, g_calls;
static Float64 g_next = -1.0;
static UInt32 g_gaps;
static bool g_after_gap[kFrames]; /* the first frame after a gap */
static UInt64 g_played;
static UInt32 g_buffer; /* frames for each call, 0: as CoreAudio likes */

static AudioObjectPropertyAddress at(AudioObjectPropertySelector s, AudioObjectPropertyScope scope) {
    return (AudioObjectPropertyAddress){s, scope, kAudioObjectPropertyElementMain};
}

static bool get(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope, void *out,
                UInt32 size) {
    AudioObjectPropertyAddress a = at(s, scope);
    return AudioObjectGetPropertyData(o, &a, 0, NULL, &size, out) == noErr;
}

static void name_of(AudioObjectID o, AudioObjectPropertySelector s, char *out, size_t size) {
    CFStringRef v = NULL;
    strlcpy(out, "?", size);
    if (get(o, s, kAudioObjectPropertyScopeGlobal, &v, sizeof v) && v) {
        CFStringGetCString(v, out, (CFIndex)size, kCFStringEncodingUTF8);
        CFRelease(v);
    }
}

static UInt32 channels(AudioObjectID o, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = at(kAudioDevicePropertyStreamConfiguration, scope);
    UInt32 size = 0, n = 0;
    if (AudioObjectGetPropertyDataSize(o, &a, 0, NULL, &size) != noErr || size == 0) return 0;
    AudioBufferList *l = calloc(1, size);
    if (l && AudioObjectGetPropertyData(o, &a, 0, NULL, &size, l) == noErr)
        for (UInt32 i = 0; i < l->mNumberBuffers; i++)
            n += l->mBuffers[i].mNumberChannels;
    free(l);
    return n;
}

/* With `want` finds the device of that name; prints all otherwise. */
static AudioObjectID devices(const char *want) {
    AudioObjectPropertyAddress a = at(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    AudioObjectID ids[32], in = 0, out = 0;
    UInt32 size = sizeof ids;
    const OSStatus rc = AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids);
    if (rc != noErr) {
        printf("no device list: %d\n", (int)rc);
        return 0;
    }
    get(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal,
        &in, sizeof in);
    get(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
        &out, sizeof out);
    const UInt32 n = size / sizeof *ids;
    if (!want) printf("%u devices\n", n);
    for (UInt32 i = 0; i < n; i++) {
        char name[128], uid[256];
        name_of(ids[i], kAudioObjectPropertyName, name, sizeof name);
        if (want && strcmp(name, want) == 0) return ids[i];
        if (want) continue;
        name_of(ids[i], kAudioDevicePropertyDeviceUID, uid, sizeof uid);
        Float64 rate = 0;
        Float32 volume = -1, db = 0;
        UInt32 transport = 0;
        get(ids[i], kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate,
            sizeof rate);
        get(ids[i], kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, &transport,
            sizeof transport);
        get(ids[i], kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, &volume,
            sizeof volume);
        get(ids[i], kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, &db, sizeof db);
        printf("%u \"%s\" uid %s transport %.4s in %u out %u rate %.0f volume %.3f %.2f dB%s%s\n", ids[i],
               name, uid, (char *)&(UInt32){CFSwapInt32HostToBig(transport)},
               channels(ids[i], kAudioObjectPropertyScopeInput),
               channels(ids[i], kAudioObjectPropertyScopeOutput), rate, (double)volume, (double)db,
               ids[i] == in ? " [default input]" : "", ids[i] == out ? " [default output]" : "");
    }
    return 0;
}

static OSStatus heard(AudioObjectID d, const AudioTimeStamp *now, const AudioBufferList *in,
                      const AudioTimeStamp *t, AudioBufferList *out, const AudioTimeStamp *to, void *ctx) {
    (void)d, (void)now, (void)out, (void)to, (void)ctx;
    const UInt32 step = in->mBuffers[0].mNumberChannels, n = in->mBuffers[0].mDataByteSize / 4u / step;
    const float *s = in->mBuffers[0].mData;
    if (g_calls++ && t->mSampleTime != g_next && g_filled < kFrames) {
        g_gaps++;
        g_after_gap[g_filled] = true;
    }
    if (g_next >= 0 && t->mSampleTime != g_next && g_gaps <= 12)
        fprintf(stderr, "gap: call %u, frame %u, %+.0f frames\n", g_calls, g_filled, t->mSampleTime - g_next);
    g_next = t->mSampleTime + n;
    for (UInt32 i = 0; i < n && g_filled < kFrames; i++)
        g_heard[g_filled++] = s[i * step];
    return noErr;
}

static OSStatus play(AudioObjectID d, const AudioTimeStamp *now, const AudioBufferList *in,
                     const AudioTimeStamp *t, AudioBufferList *out, const AudioTimeStamp *to, void *ctx) {
    (void)d, (void)now, (void)in, (void)t, (void)to, (void)ctx;
    float *s = out->mBuffers[0].mData;
    const UInt32 step = out->mBuffers[0].mNumberChannels, n = out->mBuffers[0].mDataByteSize / 4u / step;
    for (UInt32 i = 0; i < n; i++, g_played++)
        for (UInt32 c = 0; c < step; c++)
            s[i * step + c] =
                (float)((g_played < kRate ? 1.0 : 4.0) * sin(2.0 * M_PI * 440.0 * (double)g_played / kRate));
    return noErr;
}

static bool run(AudioObjectID d, AudioDeviceIOProc proc, double seconds) {
    if (g_buffer) {
        const AudioObjectPropertyAddress b =
            at(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
        AudioObjectSetPropertyData(d, &b, 0, NULL, sizeof g_buffer, &g_buffer);
        UInt32 now = 0;
        get(d, b.mSelector, b.mScope, &now, sizeof now);
        printf("buffer of %u frames, asked for %u\n", now, g_buffer);
    }
    AudioDeviceIOProcID id = NULL;
    OSStatus rc = AudioDeviceCreateIOProcID(d, proc, NULL, &id);
    if (rc == noErr) rc = AudioDeviceStart(d, id);
    if (rc == noErr) usleep((useconds_t)(seconds * 1e6));
    AudioDeviceStop(d, id);
    if (id) AudioDeviceDestroyIOProcID(d, id);
    if (rc != noErr) printf("the device does not start: %d\n", (int)rc);
    return rc == noErr;
}

static long long counter(const char *engine, const char *key) {
    io_iterator_t it = 0;
    long long v = -1;
    IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("MalumMT6893AudioEngine"), &it);
    for (io_object_t o; (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
        CFTypeRef name = IORegistryEntryCreateCFProperty(o, CFSTR("IOAudioEngineDescription"), NULL, 0);
        CFTypeRef n = IORegistryEntryCreateCFProperty(o, k, NULL, 0);
        char text[64] = "";
        if (name && CFGetTypeID(name) == CFStringGetTypeID())
            CFStringGetCString(name, text, sizeof text, kCFStringEncodingUTF8);
        if (n && strcmp(text, engine) == 0) CFNumberGetValue(n, kCFNumberLongLongType, &v);
        if (name) CFRelease(name);
        if (n) CFRelease(n);
        CFRelease(k);
    }
    IOObjectRelease(it);
    return v;
}

static int record(void) {
    const AudioObjectID d = devices("Microphone");
    if (!d) return puts("no microphone"), 1;
    if (!run(d, heard, kSeconds + 1.0)) return 1;
    /* A sine follows x[n+1] = 2 cos(w) x[n] - x[n-1]; anything lost, repeated or late does not. A busy machine makes
     * CoreAudio skip cycles. It says so in the time stamps, and only those places may break the rule. */
    const double k = 2.0 * cos(2.0 * M_PI / 100.0);
    double sum = 0, worst = 0;
    UInt32 jumps = 0;
    for (UInt32 i = 1; i + 1 < g_filled; i++) {
        const double e = fabs(g_heard[i + 1] - k * g_heard[i] + g_heard[i - 1]);
        if (e > worst) worst = e;
        if (e > 1e-6 && !g_after_gap[i + 1] && !g_after_gap[i] && jumps++ < 12)
            fprintf(stderr, "jump at frame %u: %f %f %f\n", i, (double)g_heard[i - 1], (double)g_heard[i],
                    (double)g_heard[i + 1]);
        sum += (double)g_heard[i] * g_heard[i];
    }
    const double rms = g_filled ? sqrt(sum / g_filled) : 0;
    const bool good = g_filled == kFrames && jumps == 0 && fabs(rms - 0.1 / sqrt(2.0)) < 5e-4;
    printf("record: %u frames in %u calls, %u gaps, rms %.6f, %u jumps elsewhere, largest error %.2e: %s\n",
           g_filled, g_calls, g_gaps, rms, jumps, worst, good ? "OK" : "FAILED");
    printf("record: engine calls %lld frames %lld peak %lld bad %lld\n",
           counter("Microphone", "MalumAudioCalls"), counter("Microphone", "MalumAudioFrames"),
           counter("Microphone", "MalumAudioPeak"), counter("Microphone", "MalumAudioBadCalls"));
    return good ? 0 : 1;
}

static int loud(void) {
    char args[1024] = "";
    size_t size = sizeof args;
    if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || !strstr(args, "malum_audio_sim=1"))
        return puts("play: not the simulation"), 1;
    const char *name = "Headphones";
    AudioObjectID d = devices(name);
    if (!d) d = devices(name = "Speakers");
    if (!d) return puts("no output"), 1;
    AudioObjectPropertyAddress v = at(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput);
    Float32 before = -1, now = -1;
    get(d, v.mSelector, v.mScope, &before, sizeof before);
    const OSStatus rc = AudioObjectSetPropertyData(d, &v, 0, NULL, sizeof g_volume, &g_volume);
    get(d, v.mSelector, v.mScope, &now, sizeof now);
    const long long word = counter(name, "MalumAudioVolumeWord"), top = word < 65536 ? word * 128 : 8388607;
    const bool ran = run(d, play, kSeconds);
    AudioObjectSetPropertyData(d, &v, 0, NULL, sizeof before, &before);
    const long long peak = counter(name, "MalumAudioPeak");
    const bool good = ran && rc == noErr && peak == top && counter(name, "MalumAudioBadCalls") == 0;
    printf(
        "play: %s, volume %.3f -> %.3f, peak %lld of 8388608 (limit %lld), calls %lld frames %lld loops %lld "
        "bad %lld: %s\n",
        name, (double)before, (double)now, peak, top, counter(name, "MalumAudioCalls"),
        counter(name, "MalumAudioFrames"), counter(name, "MalumAudioLoops"),
        counter(name, "MalumAudioBadCalls"), good ? "OK" : "FAILED");
    return good ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *what = argc >= 2 && argc <= 4 ? argv[1] : "";
    if (argc >= 3) g_buffer = (UInt32)strtoul(argv[2], NULL, 10);
    if (argc == 4) g_volume = strtof(argv[3], NULL);
    if (strcmp(what, "list") == 0) return devices(NULL), 0;
    if (strcmp(what, "record") == 0) return record();
    if (strcmp(what, "play") == 0) return loud();
    fputs("usage: mt6893-audio-check list|record [frames]|play [frames [volume]]\n", stderr);
    return 2;
}
