// Proximity Voice Chat (~25 m 3D spatial audio) & Contractors VR Chest Radio PTT.
// Native Windows WASAPI capture + playback + 16 kHz mono IMA-ADPCM codec (zero external deps).
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

struct VrNetVoicePkt;

void VoiceStart();
void VoiceStop();
void VoiceSetRadioPtt(bool held);
bool VoiceIsRadioPtt();
bool VoiceIsTransmitting();

// Feed incoming remote 'TVRV' packet from NetPoseThread
void VoiceOnRemotePacket(const VrNetVoicePkt& pkt);

// Device enumeration & native Settings menu controls
std::vector<std::string> VoiceListCaptureDevices();
void VoiceCycleCaptureDevice();
void VoiceApplyConfig();

// Active remote speakers (for compact HUD speaker badge)
struct VoiceSpeakerInfo {
    uint64_t senderId;
    std::string name;
    bool isRadio;
};
std::vector<VoiceSpeakerInfo> VoiceGetActiveSpeakers();

// Debug self-test (IMA-ADPCM roundtrip + WASAPI status)
void VoiceDebugCmd(const char* args);
