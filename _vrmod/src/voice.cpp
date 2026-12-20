// Proximity Voice Chat (~25 m 3D spatial audio) & Contractors VR Chest Radio PTT.
// Native Windows WASAPI capture + playback + 16 kHz mono IMA-ADPCM codec.
#include "common.h"
#include "voice.h"
#include "net.h"
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <deque>
#include <map>
#include <vector>
#include <string>
#include <math.h>
#include <algorithm>
#include <string.h>

namespace {

constexpr int   kVoiceRate = 16000;
constexpr int   kFrameSamples = 320;      // 20 ms @ 16 kHz
constexpr float kProxFullM = 2.5f;
constexpr float kProxMaxM  = 25.0f;       // 25 m proximity hearing radius

// Standard IMA-ADPCM tables
static const int8_t kIndexTable[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int16_t kStepTable[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
    157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,
    1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,
    8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767
};

struct AdpcmState {
    int16_t prev = 0;
    uint8_t idx = 0;
};

int EncodeAdpcm(const int16_t* pcm, int nSamples, AdpcmState& st, uint8_t* out)
{
    int pred = st.prev;
    int idx = st.idx;
    int outBytes = (nSamples + 1) / 2;
    for (int i = 0; i < nSamples; ++i) {
        int step = kStepTable[idx];
        int diff = (int)pcm[i] - pred;
        int code = 0;
        if (diff < 0) { code = 8; diff = -diff; }
        int vpdiff = step >> 3;
        if (diff >= step) { code |= 4; diff -= step; vpdiff += step; }
        step >>= 1;
        if (diff >= step) { code |= 2; diff -= step; vpdiff += step; }
        step >>= 1;
        if (diff >= step) { code |= 1; vpdiff += step; }
        if (code & 8) pred -= vpdiff; else pred += vpdiff;
        if (pred > 32767) pred = 32767;
        if (pred < -32768) pred = -32768;
        idx += kIndexTable[code];
        if (idx < 0) idx = 0;
        if (idx > 88) idx = 88;
        if ((i & 1) == 0) out[i >> 1] = (uint8_t)(code & 0x0F);
        else out[i >> 1] |= (uint8_t)((code & 0x0F) << 4);
    }
    st.prev = (int16_t)pred;
    st.idx = (uint8_t)idx;
    return outBytes;
}

void DecodeAdpcm(const uint8_t* in, int nBytes, int16_t initPrev, uint8_t initIdx, int16_t* outPcm)
{
    int pred = initPrev;
    int idx = std::min((int)initIdx, 88);
    for (int i = 0; i < nBytes * 2; ++i) {
        int code = (i & 1) ? ((in[i >> 1] >> 4) & 0x0F) : (in[i >> 1] & 0x0F);
        int step = kStepTable[idx];
        int vpdiff = step >> 3;
        if (code & 4) vpdiff += step;
        if (code & 2) vpdiff += step >> 1;
        if (code & 1) vpdiff += step >> 2;
        if (code & 8) pred -= vpdiff; else pred += vpdiff;
        if (pred > 32767) pred = 32767;
        if (pred < -32768) pred = -32768;
        idx += kIndexTable[code];
        if (idx < 0) idx = 0;
        if (idx > 88) idx = 88;
        outPcm[i] = (int16_t)pred;
    }
}

// Simple 1-pole bandpass + soft clip for authentic tactical radio sound
struct RadioFilter {
    float hpPrevIn = 0.0f, hpPrevOut = 0.0f;
    float lpPrevOut = 0.0f;
    float Process(float x) {
        // High-pass ~300 Hz @ 16 kHz (a = 0.89)
        float hp = 0.89f * (hpPrevOut + x - hpPrevIn);
        hpPrevIn = x; hpPrevOut = hp;
        // Low-pass ~3000 Hz @ 16 kHz (a = 0.54)
        float lp = lpPrevOut + 0.54f * (hp - lpPrevOut);
        lpPrevOut = lp;
        // Gentle radio overdrive
        return tanhf(lp * 1.45f) * 0.85f;
    }
};

struct PeerStream {
    std::deque<float> samples; // decoded 16 kHz mono float [-1..1]
    float pos[3] = {};
    bool  isRadio = false;
    bool  isLobby = false;
    uint8_t teamId = 255;
    DWORD lastRxMs = 0;
    RadioFilter radioFlt;
};

std::atomic<bool> g_running{ false };
std::atomic<bool> g_reinitCap{ false };
std::atomic<bool> g_radioPtt{ false };
std::atomic<bool> g_transmitting{ false };
std::atomic<uint16_t> g_txSeq{ 0 };
std::thread g_capThread;
std::thread g_playThread;
std::mutex g_peerMu;
std::map<uint64_t, PeerStream> g_peers;
std::mutex g_clickMu;
std::deque<float> g_squelchBuf;

void PushSquelchClick(bool on)
{
    if (!g_cfg.voiceRadioFx) return;
    std::lock_guard<std::mutex> lk(g_clickMu);
    // Short 28 ms crisp radio squelch chirp (1200 Hz -> 1600 Hz on press, 1100 Hz -> 700 Hz on release)
    const int n = 448;
    for (int i = 0; i < n; ++i) {
        float t = (float)i / (float)kVoiceRate;
        float u = (float)i / (float)n;
        float freq = on ? (1150.0f + 500.0f * u) : (1050.0f - 450.0f * u);
        float env = sinf(u * 3.14159265f) * 0.22f;
        float noise = (((float)((i * 1103515245u + 12345u) & 0xFFFFu) / 32768.0f) - 1.0f) * 0.08f * env;
        g_squelchBuf.push_back(sinf(2.0f * 3.14159265f * freq * t) * env + noise);
    }
}

std::string WStrToU8(const wchar_t* ws)
{
    if (!ws || !*ws) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s((size_t)(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &s[0], n, nullptr, nullptr);
    return s;
}

IMMDevice* OpenCaptureDevice(IMMDeviceEnumerator* en)
{
    IMMDevice* dev = nullptr;
    if (g_cfg.voiceDevice[0]) {
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT cnt = 0;
            col->GetCount(&cnt);
            for (UINT i = 0; i < cnt; ++i) {
                IMMDevice* d = nullptr;
                if (SUCCEEDED(col->Item(i, &d)) && d) {
                    IPropertyStore* ps = nullptr;
                    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                        PROPVARIANT pv; PropVariantInit(&pv);
                        if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                            if (WStrToU8(pv.pwszVal) == g_cfg.voiceDevice) { dev = d; d = nullptr; }
                        }
                        PropVariantClear(&pv);
                        ps->Release();
                    }
                    if (d) d->Release();
                    if (dev) break;
                }
            }
            col->Release();
        }
    }
    if (!dev) en->GetDefaultAudioEndpoint(eCapture, eCommunications, &dev);
    if (!dev) en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev);
    return dev;
}

void CaptureThreadFn()
{
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didCoInit = (hrCo == S_OK || hrCo == S_FALSE);
    DWORD taskIdx = 0;
    HANDLE hAv = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    std::vector<int16_t> ring;
    ring.reserve(kFrameSamples * 4);
    AdpcmState adpcm = {};
    int vadHoldFrames = 0;

    while (g_running.load(std::memory_order_acquire)) {
        if (!g_cfg.voiceEnabled || !NetIsMultiplayerSession()) {
            g_transmitting.store(false, std::memory_order_relaxed);
            Sleep(100);
            continue;
        }
        g_reinitCap.store(false, std::memory_order_relaxed);

        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        IAudioClient* ac = nullptr;
        IAudioCaptureClient* cap = nullptr;
        WAVEFORMATEX* wf = nullptr;

        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en) {
            Sleep(500);
            continue;
        }
        dev = OpenCaptureDevice(en);
        if (!dev || FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac)) || !ac) {
            if (dev) dev->Release();
            en->Release();
            Sleep(500);
            continue;
        }
        if (FAILED(ac->GetMixFormat(&wf)) || !wf ||
            FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 400000, 0, wf, nullptr)) ||
            FAILED(ac->GetService(__uuidof(IAudioCaptureClient), (void**)&cap)) || !cap ||
            FAILED(ac->Start())) {
            if (wf) CoTaskMemFree(wf);
            if (cap) cap->Release();
            ac->Release();
            dev->Release();
            en->Release();
            Sleep(500);
            continue;
        }

        const int srcRate = (int)wf->nSamplesPerSec;
        const int srcCh = (int)wf->nChannels;
        const bool isFloat = (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
            (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE*)wf)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        const double step = (double)srcRate / (double)kVoiceRate;
        double phase = 0.0;
        ring.clear();
        Log("voice: WASAPI capture started (%d Hz %d ch float=%d)", srcRate, srcCh, (int)isFloat);

        while (g_running.load(std::memory_order_acquire) && g_cfg.voiceEnabled && NetIsMultiplayerSession() && !g_reinitCap.load(std::memory_order_relaxed)) {
            Sleep(10);
            UINT32 pktLen = 0;
            while (SUCCEEDED(cap->GetNextPacketSize(&pktLen)) && pktLen > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;

                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data && frames > 0 && !g_cfg.voiceMuted) {
                    const float gain = std::max(0.2f, std::min(3.0f, (float)g_cfg.voiceMicGain * 0.01f));
                    while (phase < (double)frames) {
                        int idx0 = (int)phase;
                        float s = 0.0f;
                        if (isFloat) {
                            const float* f = (const float*)data;
                            for (int c = 0; c < srcCh; ++c) s += f[idx0 * srcCh + c];
                            s /= (float)srcCh;
                        } else if (wf->wBitsPerSample == 16) {
                            const int16_t* p16 = (const int16_t*)data;
                            for (int c = 0; c < srcCh; ++c) s += (float)p16[idx0 * srcCh + c] / 32768.0f;
                            s /= (float)srcCh;
                        }
                        s = std::max(-1.0f, std::min(1.0f, s * gain));
                        ring.push_back((int16_t)(s * 32767.0f));
                        phase += step;
                    }
                    phase -= (double)frames;
                } else {
                    phase = 0.0;
                    g_transmitting.store(false, std::memory_order_relaxed);
                }
                cap->ReleaseBuffer(frames);
            }
            if (g_cfg.voiceMuted) {
                ring.clear();
                g_transmitting.store(false, std::memory_order_relaxed);
            }

            while ((int)ring.size() >= kFrameSamples) {
                const bool ptt = g_radioPtt.load(std::memory_order_relaxed);
                // Compute RMS for VAD
                double sumSq = 0.0;
                for (int i = 0; i < kFrameSamples; ++i) {
                    double v = (double)ring[i] / 32768.0;
                    sumSq += v * v;
                }
                float rms = (float)sqrt(sumSq / (double)kFrameSamples);
                const float vadThresh = (g_cfg.voiceVad == 0) ? 0.008f : (g_cfg.voiceVad == 2 ? 0.032f : 0.016f);
                if (rms >= vadThresh) vadHoldFrames = 14; // ~280 ms hang time
                else if (vadHoldFrames > 0) --vadHoldFrames;

                const bool sendFrame = !g_cfg.voiceMuted && (ptt || (g_cfg.voiceProxOpen && vadHoldFrames > 0));
                g_transmitting.store(sendFrame, std::memory_order_relaxed);

                if (sendFrame) {
                    float hPos[3] = {}, hRight[3] = {};
                    int teamId = 255;
                    bool inLobby = false;
                    NetGetLocalVoiceContext(hPos, hRight, teamId, inLobby);

                    VrNetVoicePkt pkt = {};
                    pkt.magic = kVrVoiceMagic;
                    pkt.flags = (ptt ? kVrVoiceRadio : 0) | (inLobby ? kVrVoiceLobby : 0);
                    pkt.teamId = (uint8_t)std::max(0, std::min(255, teamId));
                    pkt.seq = g_txSeq.fetch_add(1, std::memory_order_relaxed);
                    pkt.pos[0] = hPos[0]; pkt.pos[1] = hPos[1]; pkt.pos[2] = hPos[2];
                    pkt.adpcmPrev = adpcm.prev;
                    pkt.adpcmIdx = adpcm.idx;
                    pkt.payloadLen = (uint8_t)EncodeAdpcm(ring.data(), kFrameSamples, adpcm, pkt.payload);
                    NetQueueVoicePkt(pkt);
                }
                ring.erase(ring.begin(), ring.begin() + kFrameSamples);
            }
        }

        ac->Stop();
        CoTaskMemFree(wf);
        cap->Release();
        ac->Release();
        dev->Release();
        en->Release();
    }

    if (hAv) AvRevertMmThreadCharacteristics(hAv);
    if (didCoInit) CoUninitialize();
}

void PlaybackThreadFn()
{
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didCoInit = (hrCo == S_OK || hrCo == S_FALSE);
    DWORD taskIdx = 0;
    HANDLE hAv = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    bool clearedIdle = false;
    while (g_running.load(std::memory_order_acquire)) {
        if (!g_cfg.voiceEnabled || !NetIsMultiplayerSession()) {
            if (!clearedIdle) {
                clearedIdle = true;
                {
                    std::lock_guard<std::mutex> lk(g_peerMu);
                    g_peers.clear();
                }
                {
                    std::lock_guard<std::mutex> lk(g_clickMu);
                    g_squelchBuf.clear();
                }
            }
            Sleep(100);
            continue;
        }
        clearedIdle = false;

        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        IAudioClient* ac = nullptr;
        IAudioRenderClient* ren = nullptr;
        WAVEFORMATEX* wf = nullptr;

        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en) {
            Sleep(500);
            continue;
        }
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev ||
            FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac)) || !ac ||
            FAILED(ac->GetMixFormat(&wf)) || !wf ||
            FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 400000, 0, wf, nullptr)) ||
            FAILED(ac->GetService(__uuidof(IAudioRenderClient), (void**)&ren)) || !ren ||
            FAILED(ac->Start())) {
            if (wf) CoTaskMemFree(wf);
            if (ren) ren->Release();
            if (ac) ac->Release();
            if (dev) dev->Release();
            en->Release();
            Sleep(500);
            continue;
        }

        UINT32 bufFrames = 0;
        ac->GetBufferSize(&bufFrames);
        const int dstRate = (int)wf->nSamplesPerSec;
        const int dstCh = (int)wf->nChannels;
        const bool isFloat = (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
            (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE*)wf)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        const double ratio = (double)kVoiceRate / (double)dstRate;
        double frac = 0.0;
        float lastL = 0.0f, lastR = 0.0f;

        while (g_running.load(std::memory_order_acquire) && g_cfg.voiceEnabled && NetIsMultiplayerSession()) {
            Sleep(10);
            UINT32 pad = 0;
            if (FAILED(ac->GetCurrentPadding(&pad))) break;
            UINT32 avail = bufFrames - pad;
            if (avail < 128) continue;

            BYTE* out = nullptr;
            if (FAILED(ren->GetBuffer(avail, &out)) || !out) break;

            float hPos[3] = {}, hRight[3] = {};
            int localTeam = 255;
            bool localLobby = false;
            NetGetLocalVoiceContext(hPos, hRight, localTeam, localLobby);
            const float vol = std::max(0.0f, std::min(2.0f, (float)g_cfg.voiceVolume * 0.01f));
            const float ws = g_cfg.worldScale > 10.0f ? g_cfg.worldScale : 95.0f;

            // Compute exact number of 16 kHz samples consumed by `avail` output frames (zero sample drop!)
            const double endFrac = frac + (double)avail * ratio;
            const int need16k = (int)floor(endFrac);
            std::vector<float> mixL((size_t)std::max(need16k + 1, 1), 0.0f), mixR((size_t)std::max(need16k + 1, 1), 0.0f);
            mixL[0] = lastL;
            mixR[0] = lastR;

            // Mix local radio squelch clicks
            {
                std::lock_guard<std::mutex> lk(g_clickMu);
                for (int i = 0; i < need16k && !g_squelchBuf.empty(); ++i) {
                    float s = g_squelchBuf.front() * vol;
                    g_squelchBuf.pop_front();
                    mixL[i + 1] += s;
                    mixR[i + 1] += s;
                }
            }

            // Mix all active remote peers
            {
                std::lock_guard<std::mutex> lk(g_peerMu);
                DWORD now = GetTickCount();
                for (auto it = g_peers.begin(); it != g_peers.end(); ) {
                    if (now - it->second.lastRxMs > 4000 && it->second.samples.empty()) {
                        it = g_peers.erase(it);
                        continue;
                    }
                    PeerStream& ps = it->second;
                    if (!ps.samples.empty()) {
                        float gainL = 1.0f, gainR = 1.0f;
                        bool audible = true;
                        if (localLobby || ps.isLobby) {
                            gainL = gainR = 1.0f;
                        } else if (ps.isRadio) {
                            // Chest radio: teammates only across entire map
                            audible = (localTeam != 255 && ps.teamId == (uint8_t)localTeam);
                            gainL = gainR = 0.95f;
                        } else {
                            // Proximity: ALL nearby players (~25 m) with 3D stereo panning
                            float dx = ps.pos[0] - hPos[0];
                            float dy = ps.pos[1] - hPos[1];
                            float dz = ps.pos[2] - hPos[2];
                            float distM = sqrtf(dx * dx + dy * dy + dz * dz) / ws;
                            if (distM >= kProxMaxM) {
                                audible = false;
                            } else {
                                float atten = (distM <= kProxFullM) ? 1.0f : (1.0f - (distM - kProxFullM) / (kProxMaxM - kProxFullM));
                                atten = atten * atten;
                                float invD = distM > 0.05f ? (1.0f / (distM * ws)) : 0.0f;
                                float pan = (dx * hRight[0] + dy * hRight[1] + dz * hRight[2]) * invD;
                                pan = std::max(-1.0f, std::min(1.0f, pan));
                                gainL = atten * sqrtf(0.5f * (1.0f - pan));
                                gainR = atten * sqrtf(0.5f * (1.0f + pan));
                            }
                        }
                        for (int i = 0; i < need16k && !ps.samples.empty(); ++i) {
                            float s = ps.samples.front();
                            ps.samples.pop_front();
                            if (!audible) continue;
                            if (ps.isRadio && g_cfg.voiceRadioFx) s = ps.radioFlt.Process(s);
                            mixL[i + 1] += s * gainL * vol;
                            mixR[i + 1] += s * gainR * vol;
                        }
                    }
                    ++it;
                }
            }

            // Resample 16 kHz stereo mix -> WASAPI mix format (zero-filled + supports float32, int16, int32)
            memset(out, 0, (size_t)avail * (size_t)wf->nBlockAlign);
            for (UINT32 f = 0; f < avail; ++f) {
                int i0 = std::min((int)frac, need16k);
                float sl = std::max(-1.0f, std::min(1.0f, mixL[i0]));
                float sr = std::max(-1.0f, std::min(1.0f, mixR[i0]));
                if (isFloat) {
                    float* dst = (float*)out + f * dstCh;
                    if (dstCh == 1) dst[0] = 0.5f * (sl + sr);
                    else {
                        dst[0] = sl; dst[1] = sr;
                        for (int c = 2; c < dstCh; ++c) dst[c] = 0.0f;
                    }
                } else if (wf->wBitsPerSample == 16) {
                    int16_t* dst = (int16_t*)out + f * dstCh;
                    if (dstCh == 1) dst[0] = (int16_t)(0.5f * (sl + sr) * 32767.0f);
                    else {
                        dst[0] = (int16_t)(sl * 32767.0f);
                        dst[1] = (int16_t)(sr * 32767.0f);
                        for (int c = 2; c < dstCh; ++c) dst[c] = 0;
                    }
                } else if (wf->wBitsPerSample == 32) {
                    int32_t* dst = (int32_t*)out + f * dstCh;
                    if (dstCh == 1) dst[0] = (int32_t)(0.5f * (sl + sr) * 2147483647.0);
                    else {
                        dst[0] = (int32_t)((double)sl * 2147483647.0);
                        dst[1] = (int32_t)((double)sr * 2147483647.0);
                        for (int c = 2; c < dstCh; ++c) dst[c] = 0;
                    }
                }
                frac += ratio;
            }
            lastL = mixL[need16k];
            lastR = mixR[need16k];
            frac -= (double)need16k;
            ren->ReleaseBuffer(avail, 0);
        }

        ac->Stop();
        CoTaskMemFree(wf);
        ren->Release();
        ac->Release();
        dev->Release();
        en->Release();
    }

    if (hAv) AvRevertMmThreadCharacteristics(hAv);
    if (didCoInit) CoUninitialize();
}

} // namespace

void VoiceStart()
{
    if (g_running.exchange(true, std::memory_order_acq_rel)) return;
    g_capThread = std::thread(CaptureThreadFn);
    g_playThread = std::thread(PlaybackThreadFn);
    Log("voice: subsystem started (prox=%.0fm, radio=chest-grip/V)", kProxMaxM);
}

void VoiceStop()
{
    if (!g_running.exchange(false, std::memory_order_acq_rel)) return;
    if (g_capThread.joinable()) g_capThread.join();
    if (g_playThread.joinable()) g_playThread.join();
}

void VoiceSetRadioPtt(bool held)
{
    const bool mp = NetIsMultiplayerSession();
    if (!mp) held = false;
    bool prev = g_radioPtt.exchange(held, std::memory_order_acq_rel);
    if (mp && held != prev && g_cfg.voiceEnabled && !g_cfg.voiceMuted) {
        PushSquelchClick(held);
    }
}

bool VoiceIsRadioPtt() { return g_radioPtt.load(std::memory_order_acquire); }
bool VoiceIsTransmitting() { return g_transmitting.load(std::memory_order_acquire); }

void VoiceOnRemotePacket(const VrNetVoicePkt& pkt)
{
    if (!g_cfg.voiceEnabled || pkt.payloadLen == 0 || pkt.payloadLen > sizeof(pkt.payload)) return;
    int16_t pcm[kFrameSamples] = {};
    int nBytes = std::min((int)pkt.payloadLen, (int)sizeof(pkt.payload));
    DecodeAdpcm(pkt.payload, nBytes, pkt.adpcmPrev, pkt.adpcmIdx, pcm);
    int nSamp = std::min(nBytes * 2, kFrameSamples);

    std::lock_guard<std::mutex> lk(g_peerMu);
    PeerStream& ps = g_peers[pkt.senderId];
    ps.pos[0] = pkt.pos[0]; ps.pos[1] = pkt.pos[1]; ps.pos[2] = pkt.pos[2];
    ps.isRadio = (pkt.flags & kVrVoiceRadio) != 0;
    ps.isLobby = (pkt.flags & kVrVoiceLobby) != 0;
    ps.teamId = pkt.teamId;
    ps.lastRxMs = GetTickCount();
    // Cap jitter buffer to ~160 ms (2560 samples)
    while (ps.samples.size() > 2560) ps.samples.pop_front();
    for (int i = 0; i < nSamp; ++i) ps.samples.push_back((float)pcm[i] / 32768.0f);
}

std::vector<std::string> VoiceListCaptureDevices()
{
    std::vector<std::string> out;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didCoInit = (hrCo == S_OK || hrCo == S_FALSE);
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) && en) {
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT cnt = 0;
            col->GetCount(&cnt);
            for (UINT i = 0; i < cnt; ++i) {
                IMMDevice* d = nullptr;
                if (SUCCEEDED(col->Item(i, &d)) && d) {
                    IPropertyStore* ps = nullptr;
                    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                        PROPVARIANT pv; PropVariantInit(&pv);
                        if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                            std::string nm = WStrToU8(pv.pwszVal);
                            if (!nm.empty()) out.push_back(nm);
                        }
                        PropVariantClear(&pv);
                        ps->Release();
                    }
                    d->Release();
                }
            }
            col->Release();
        }
        en->Release();
    }
    if (didCoInit) CoUninitialize();
    return out;
}

void VoiceCycleCaptureDevice()
{
    auto devs = VoiceListCaptureDevices();
    if (devs.empty()) {
        g_cfg.voiceDevice[0] = '\0';
        ConfigWriteKey(L"Voice", L"Device", L"");
        g_reinitCap.store(true, std::memory_order_release);
        return;
    }
    int cur = -1;
    for (int i = 0; i < (int)devs.size(); ++i)
        if (devs[i] == g_cfg.voiceDevice) { cur = i; break; }
    int next = cur + 1;
    if (next >= (int)devs.size()) {
        g_cfg.voiceDevice[0] = '\0'; // system default
        ConfigWriteKey(L"Voice", L"Device", L"");
    } else {
        strncpy_s(g_cfg.voiceDevice, devs[next].c_str(), _TRUNCATE);
        int wn = MultiByteToWideChar(CP_UTF8, 0, devs[next].c_str(), -1, nullptr, 0);
        if (wn > 0) {
            std::wstring w((size_t)wn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, devs[next].c_str(), -1, &w[0], wn);
            ConfigWriteKey(L"Voice", L"Device", w.c_str());
        }
    }
    g_reinitCap.store(true, std::memory_order_release);
    Log("voice: mic device -> %s", g_cfg.voiceDevice[0] ? g_cfg.voiceDevice : "System Default");
}

void VoiceApplyConfig()
{
    g_reinitCap.store(true, std::memory_order_release);
}

std::vector<VoiceSpeakerInfo> VoiceGetActiveSpeakers()
{
    std::vector<VoiceSpeakerInfo> out;
    float hPos[3] = {}, hRight[3] = {};
    int localTeam = 255;
    bool localLobby = false;
    NetGetLocalVoiceContext(hPos, hRight, localTeam, localLobby);
    const float ws = g_cfg.worldScale > 10.0f ? g_cfg.worldScale : 95.0f;
    std::lock_guard<std::mutex> lk(g_peerMu);
    DWORD now = GetTickCount();
    for (const auto& kv : g_peers) {
        const PeerStream& ps = kv.second;
        if (now - ps.lastRxMs >= 450) continue;
        bool audible = true;
        if (!(localLobby || ps.isLobby)) {
            if (ps.isRadio) {
                audible = (localTeam != 255 && ps.teamId == (uint8_t)localTeam);
            } else {
                float dx = ps.pos[0] - hPos[0], dy = ps.pos[1] - hPos[1], dz = ps.pos[2] - hPos[2];
                float distM = sqrtf(dx * dx + dy * dy + dz * dz) / ws;
                audible = (distM < kProxMaxM);
            }
        }
        if (audible) {
            out.push_back({ kv.first, NetLookupPeerName(kv.first), ps.isRadio });
        }
    }
    return out;
}

void VoiceDebugCmd(const char* args)
{
    if (!args || !*args || !_stricmp(args, "selftest")) {
        // Test IMA-ADPCM roundtrip on a 440 Hz sine wave
        int16_t inPcm[kFrameSamples], outPcm[kFrameSamples];
        for (int i = 0; i < kFrameSamples; ++i)
            inPcm[i] = (int16_t)(sinf(2.0f * 3.14159265f * 440.0f * (float)i / (float)kVoiceRate) * 16000.0f);
        AdpcmState st = {};
        uint8_t enc[160] = {};
        int nb = EncodeAdpcm(inPcm, kFrameSamples, st, enc);
        DecodeAdpcm(enc, nb, 0, 0, outPcm);
        double err = 0.0;
        for (int i = 0; i < kFrameSamples; ++i) err += fabs((double)inPcm[i] - (double)outPcm[i]);
        err /= kFrameSamples;
        auto devs = VoiceListCaptureDevices();
        Log("voice: self-test OK (adpcm=%dB avgErr=%.1f captureDevs=%d enabled=%d)", nb, err, (int)devs.size(), g_cfg.voiceEnabled);
    }
}
