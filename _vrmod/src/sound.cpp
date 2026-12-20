// The mod's own short sounds (the T.E.C.H. pockets, item 7 of the 2026-11-16 list: "arming and disarming marked by a
// look, a vibration and a sound"). Synthesized once into in-memory WAVs and played with winmm's PlaySound by a thread
// of their own (the first PlaySound opens the audio device - not on the input thread); one at a time, a new one cuts
// the one playing. [Input] TechSound (0 off), TechSoundVolume (0..1).
#include "common.h"
#include <mmsystem.h>
#include <math.h>
#include <string.h>
#include <mutex>
#pragma comment(lib, "winmm.lib")

namespace {

const int kRate = 22050;

struct Wav { std::vector<uint8_t> bytes; };
Wav g_wav[kSndCount];
float g_builtVolume = -1.0f;
volatile LONG g_want = -1;
HANDLE g_event, g_thread;

// a tone sweeping from f0 to f1 Hz, attack / decay in seconds, added into s from sample "at"
void Tone(std::vector<float>& s, float at, float dur, float f0, float f1, float amp, float attack, float decay, float harm = 0.0f)
{
    int a = (int)(at * kRate), n = (int)(dur * kRate);
    if ((int)s.size() < a + n) s.resize(a + n, 0.0f);
    double ph = 0.0;
    for (int i = 0; i < n; i++) {
        float t = (float)i / kRate, k = (float)i / n;
        float f = f0 + (f1 - f0) * k;
        ph += 2.0 * 3.14159265358979 * f / kRate;
        float env = std::min(attack > 0 ? t / attack : 1.0f, 1.0f) * std::min(decay > 0 ? (dur - t) / decay : 1.0f, 1.0f);
        if (env < 0) env = 0;
        s[a + i] += amp * env * (float)(sin(ph) + harm * sin(2.0 * ph));
    }
}

// a noise burst through a one-pole low-pass (lp 0..1: the cut), band-passed by taking off a slower one
void Noise(std::vector<float>& s, float at, float dur, float amp, float lp0, float lp1, float attack, float decay)
{
    int a = (int)(at * kRate), n = (int)(dur * kRate);
    if ((int)s.size() < a + n) s.resize(a + n, 0.0f);
    uint32_t r = 0x12345u;
    float y = 0, y2 = 0;
    for (int i = 0; i < n; i++) {
        float t = (float)i / kRate, k = (float)i / n;
        r = r * 1664525u + 1013904223u;
        float x = ((r >> 9) / 4194304.0f) - 1.0f;
        float lp = lp0 + (lp1 - lp0) * k;
        y += lp * (x - y);
        y2 += 0.02f * (y - y2);
        float env = std::min(attack > 0 ? t / attack : 1.0f, 1.0f) * std::min(decay > 0 ? (dur - t) / decay : 1.0f, 1.0f);
        if (env < 0) env = 0;
        s[a + i] += amp * env * (y - y2) * 3.0f;
    }
}

void Pack(Wav& w, const std::vector<float>& s, float volume)
{
    uint32_t n = (uint32_t)s.size(), data = n * 2;
    w.bytes.assign(44 + data, 0);
    uint8_t* b = w.bytes.data();
    auto u32 = [&](int o, uint32_t v) { memcpy(b + o, &v, 4); };
    auto u16 = [&](int o, uint16_t v) { memcpy(b + o, &v, 2); };
    memcpy(b, "RIFF", 4); u32(4, 36 + data); memcpy(b + 8, "WAVEfmt ", 8);
    u32(16, 16); u16(20, 1); u16(22, 1); u32(24, kRate); u32(28, kRate * 2); u16(32, 2); u16(34, 16);
    memcpy(b + 36, "data", 4); u32(40, data);
    for (uint32_t i = 0; i < n; i++) {
        float v = std::max(-1.0f, std::min(1.0f, s[i] * volume));
        int16_t q = (int16_t)(v * 32000.0f);
        memcpy(b + 44 + i * 2, &q, 2);
    }
}

void Build(float volume)
{
    std::vector<float> s;
    // the item rising out of the pocket: a soft shimmer up
    s.clear(); Tone(s, 0, 0.12f, 700, 1300, 0.10f, 0.03f, 0.08f, 0.2f); Pack(g_wav[kSndReveal], s, volume);
    // taken: a thump and a click
    s.clear(); Tone(s, 0, 0.07f, 220, 120, 0.35f, 0.002f, 0.06f); Tone(s, 0, 0.02f, 2400, 1800, 0.12f, 0.001f, 0.015f);
    Pack(g_wav[kSndTake], s, volume);
    // armed: two beeps rising, with a click before
    s.clear(); Tone(s, 0, 0.012f, 3000, 2500, 0.15f, 0.001f, 0.01f); Tone(s, 0.02f, 0.07f, 880, 880, 0.22f, 0.004f, 0.02f, 0.3f);
    Tone(s, 0.11f, 0.11f, 1320, 1320, 0.24f, 0.004f, 0.05f, 0.3f); Pack(g_wav[kSndArm], s, volume);
    // disarmed: the same two falling
    s.clear(); Tone(s, 0, 0.07f, 1320, 1320, 0.20f, 0.004f, 0.02f, 0.3f); Tone(s, 0.09f, 0.12f, 660, 620, 0.20f, 0.004f, 0.06f, 0.3f);
    Pack(g_wav[kSndDisarm], s, volume);
    // armed, every half second: a short high beep
    s.clear(); Tone(s, 0, 0.045f, 1760, 1760, 0.13f, 0.003f, 0.02f, 0.2f); Pack(g_wav[kSndBeep], s, volume);
    // thrown: a whoosh, then the item's start (a chirp up)
    s.clear(); Noise(s, 0, 0.28f, 0.45f, 0.08f, 0.35f, 0.06f, 0.18f); Tone(s, 0.05f, 0.18f, 500, 1500, 0.08f, 0.02f, 0.1f);
    Pack(g_wav[kSndThrow], s, volume);
    // gone: a pop down with a burst
    s.clear(); Tone(s, 0, 0.16f, 520, 70, 0.32f, 0.002f, 0.12f, 0.2f); Noise(s, 0, 0.12f, 0.35f, 0.5f, 0.1f, 0.002f, 0.1f);
    Tone(s, 0.02f, 0.25f, 1800, 2600, 0.05f, 0.01f, 0.2f); Pack(g_wav[kSndPop], s, volume);
    // put back: a low click down
    s.clear(); Tone(s, 0, 0.09f, 420, 260, 0.25f, 0.003f, 0.07f); Tone(s, 0, 0.015f, 1600, 1400, 0.08f, 0.001f, 0.01f);
    Pack(g_wav[kSndBack], s, volume);
    // melee recharged: crisp subtle Energon metallic chime-tick (non-intrusive ready cue)
    s.clear(); Tone(s, 0, 0.022f, 2200, 2750, 0.09f, 0.002f, 0.018f, 0.15f);
    Tone(s, 0.018f, 0.055f, 1380, 1840, 0.10f, 0.004f, 0.042f, 0.25f);
    Pack(g_wav[kSndMeleeReady], s, volume);
    // wrist dock hover: subtle high-tech Arkham holographic tick-shimmer
    s.clear(); Tone(s, 0, 0.028f, 1320, 1860, 0.08f, 0.003f, 0.022f, 0.22f);
    Tone(s, 0.014f, 0.036f, 2240, 2680, 0.05f, 0.004f, 0.028f, 0.12f);
    Pack(g_wav[kSndWristHover], s, volume);
    // wrist dock activate: crisp double sci-fi engage confirmation
    s.clear(); Tone(s, 0, 0.016f, 2600, 1900, 0.14f, 0.001f, 0.012f, 0.15f);
    Tone(s, 0.010f, 0.060f, 620, 980, 0.18f, 0.003f, 0.045f, 0.30f);
    Tone(s, 0.068f, 0.095f, 1080, 1560, 0.20f, 0.004f, 0.075f, 0.25f);
    Pack(g_wav[kSndWristActivate], s, volume);
    // grapple fire: pneumatic sub-punch + metallic cable-zing sweep + air burst
    s.clear();
    Tone(s, 0.0f, 0.085f, 180, 65, 0.42f, 0.002f, 0.070f, 0.25f);
    Tone(s, 0.005f, 0.11f, 920, 2650, 0.18f, 0.004f, 0.085f, 0.20f);
    Noise(s, 0.0f, 0.11f, 0.34f, 0.45f, 0.12f, 0.002f, 0.09f);
    Pack(g_wav[kSndGrappleFire], s, volume);
    // grapple latch: heavy magnetic metallic CLANK + deep lock thud
    s.clear();
    Tone(s, 0.0f, 0.095f, 145, 55, 0.50f, 0.001f, 0.080f, 0.30f);
    Tone(s, 0.0f, 0.055f, 1480, 1290, 0.28f, 0.001f, 0.045f, 0.35f);
    Tone(s, 0.003f, 0.045f, 2210, 1980, 0.20f, 0.001f, 0.038f, 0.20f);
    Noise(s, 0.0f, 0.032f, 0.42f, 0.65f, 0.18f, 0.001f, 0.025f);
    Pack(g_wav[kSndGrappleLatch], s, volume);
    // grapple winch ratchet: sharp mechanical tooth click
    s.clear();
    Tone(s, 0.0f, 0.022f, 2450, 1550, 0.22f, 0.001f, 0.018f, 0.25f);
    Tone(s, 0.0f, 0.028f, 340, 190, 0.24f, 0.001f, 0.022f, 0.20f);
    Noise(s, 0.0f, 0.016f, 0.22f, 0.55f, 0.25f, 0.001f, 0.012f);
    Pack(g_wav[kSndGrappleRatchet], s, volume);
    // grapple snap/yield: explosive cable tension release + metallic twang + bass thump
    s.clear();
    Tone(s, 0.0f, 0.13f, 210, 48, 0.48f, 0.001f, 0.11f, 0.25f);
    Tone(s, 0.0f, 0.11f, 1880, 620, 0.24f, 0.002f, 0.09f, 0.30f);
    Noise(s, 0.0f, 0.075f, 0.44f, 0.70f, 0.14f, 0.001f, 0.06f);
    Pack(g_wav[kSndGrappleSnap], s, volume);
    // heavy fall landing: weighty hydraulic chassis thud + metallic suspension settle
    s.clear();
    Tone(s, 0.0f, 0.15f, 115, 42, 0.50f, 0.002f, 0.13f, 0.25f);
    Tone(s, 0.008f, 0.09f, 320, 140, 0.18f, 0.002f, 0.075f, 0.20f);
    Noise(s, 0.0f, 0.08f, 0.28f, 0.35f, 0.10f, 0.002f, 0.065f);
    Pack(g_wav[kSndLandHeavy], s, volume);
    // reload complete: crisp Cybertronian bolt/chamber lock-in click
    s.clear();
    Tone(s, 0.0f, 0.020f, 1850, 2400, 0.11f, 0.001f, 0.016f, 0.15f);
    Tone(s, 0.006f, 0.030f, 480, 320, 0.14f, 0.001f, 0.024f, 0.20f);
    Pack(g_wav[kSndReloadClick], s, volume);
    // sword clash: Energon blade-on-blade metallic ring + impact body + spark crackle
    s.clear();
    Tone(s, 0.0f, 0.12f, 1680, 1420, 0.26f, 0.001f, 0.10f, 0.35f);
    Tone(s, 0.004f, 0.10f, 2540, 2180, 0.18f, 0.001f, 0.085f, 0.25f);
    Tone(s, 0.0f, 0.11f, 190, 70, 0.40f, 0.001f, 0.09f, 0.25f);
    Noise(s, 0.0f, 0.065f, 0.36f, 0.78f, 0.22f, 0.001f, 0.055f);
    Pack(g_wav[kSndBladeClash], s, volume);
    g_builtVolume = volume;
}

DWORD WINAPI Player(void*)
{
    for (;;) {
        WaitForSingleObject(g_event, INFINITE);
        LONG k = InterlockedExchange(&g_want, -1);
        if (k < 0 || k >= kSndCount) continue;
        float vol = std::max(0.0f, std::min(g_cfg.techSoundVolume, 1.0f));
        if (vol != g_builtVolume) {
            PlaySoundW(nullptr, nullptr, 0);
            Build(vol);   // (only this thread touches the WAVs)
        }
        PlaySoundW((LPCWSTR)g_wav[k].bytes.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }
}

}  // namespace

void VRSound(int kind)
{
    if (!g_cfg.techSound || kind < 0 || kind >= kSndCount) return;
    static std::once_flag g_initOnce;
    std::call_once(g_initOnce, []() {
        g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_event) g_thread = CreateThread(nullptr, 0, Player, nullptr, 0, nullptr);
    });
    if (!g_thread || !g_event) return;
    InterlockedExchange(&g_want, kind);
    SetEvent(g_event);
}
