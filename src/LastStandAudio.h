#pragma once

#include <string>

// Self-contained Win32 WASAPI (with waveOut fallback) audio engine for LastStand.
// Uses an isolated WASAPI audio session GUID so that ducking Kenshi's own audio
// sessions to 0 and ramping them back over 4 seconds never mutes LastStand's WAVs.
class LastStandAudio
{
public:
    LastStandAudio();
    ~LastStandAudio();

    bool Init(const std::string& assetsDir);
    void Shutdown();

    // Immediately ducks all other audio sessions belonging to Kenshi.exe to 0,
    // starts the 4.0-second linear volume restore ramp, and plays observerlaugh + laststandheartbeat.
    void TriggerDuckAndInitialSounds();

    // Plays laststanddrone.wav (triggered at +2.0s).
    void PlayDrone();

    // Smoothly ramps ducked Kenshi audio sessions from 0 -> original volume over 4.0s.
    void UpdateDucking(float elapsedSec);

    // Cancels active playback/ducking (e.g. on game reset). If ducked, restores original volumes.
    void CancelAndRestore();

private:
    struct Impl;
    Impl* m_impl;

    LastStandAudio(const LastStandAudio&);
    LastStandAudio& operator=(const LastStandAudio&);
};
