#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <ksmedia.h>

#include <Debug.h>
#include <kenshi/Globals.h>
#include <kenshi/OptionsHolder.h>
#include "LastStandAudio.h"

#include <vector>
#include <cstring>
#include <cmath>
#include <stdint.h>

// Dedicated WASAPI session GUID for LastStand plugin audio playback.
// {7B49E3C2-94D1-4A8F-B1E6-5C2A8E41F907}
static const GUID K_LASTSTAND_AUDIO_SESSION_GUID =
{ 0x7b49e3c2, 0x94d1, 0x4a8f, { 0xb1, 0xe6, 0x5c, 0x2a, 0x8e, 0x41, 0xf9, 0x07 } };

typedef int (__cdecl *AK_SetRTPCValue_Fn)(
    const char* in_pszRtpcName,
    float in_value,
    uint64_t in_gameObjectID,
    long in_uValueChangeDuration,
    int in_eFadeCurve,
    bool in_bBypassInternalValueInterpolation);

static const uint64_t K_AK_INVALID_GAME_OBJECT = 0xFFFFFFFFFFFFFFFFULL;
static const int K_AK_CURVE_LINEAR = 4;
static const float K_VOLUME_FADE_DURATION = 6.7f;
static const float K_VOLUME_FADE_MIN = 0.10f;

static bool IsSameGuid(const GUID& a, const GUID& b)
{
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

static int16_t ReadS16LE(const uint8_t* p)
{
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

struct WavClip
{
    uint32_t sampleRate;
    size_t frameCount;
    std::vector<float> stereoSamples; // Interleaved L, R in [-1.0f, 1.0f]

    WavClip() : sampleRate(44100), frameCount(0) {}
};

struct ActiveVoice
{
    const WavClip* clip;
    double position; // In source frames
    bool active;

    ActiveVoice() : clip(NULL), position(0.0), active(false) {}
};

static bool LoadWavFile(const std::string& path, WavClip& outClip)
{
    HMMIO hmmio = mmioOpenA(const_cast<LPSTR>(path.c_str()), NULL, MMIO_READ | MMIO_ALLOCBUF);
    if (hmmio == NULL)
    {
        ErrorLog("LastStandAudio: Failed to open WAV file: " + path);
        return false;
    }

    MMCKINFO riffChunk;
    std::memset(&riffChunk, 0, sizeof(riffChunk));
    riffChunk.fccType = mmioFOURCC('W', 'A', 'V', 'E');
    if (mmioDescend(hmmio, &riffChunk, NULL, MMIO_FINDRIFF) != MMSYSERR_NOERROR)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Invalid RIFF/WAVE header: " + path);
        return false;
    }

    MMCKINFO fmtChunk;
    std::memset(&fmtChunk, 0, sizeof(fmtChunk));
    fmtChunk.ckid = mmioFOURCC('f', 'm', 't', ' ');
    if (mmioDescend(hmmio, &fmtChunk, &riffChunk, MMIO_FINDCHUNK) != MMSYSERR_NOERROR || fmtChunk.cksize < 16)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Missing or invalid fmt chunk in WAV: " + path);
        return false;
    }

    WAVEFORMATEXTENSIBLE wfex;
    std::memset(&wfex, 0, sizeof(wfex));
    DWORD fmtRead = (fmtChunk.cksize < (DWORD)sizeof(wfex)) ? fmtChunk.cksize : (DWORD)sizeof(wfex);
    if (mmioRead(hmmio, (HPSTR)&wfex, (LONG)fmtRead) != (LONG)fmtRead)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Failed reading fmt chunk in WAV: " + path);
        return false;
    }
    mmioAscend(hmmio, &fmtChunk, 0);

    uint16_t audioFormat = wfex.Format.wFormatTag;
    uint16_t channels = wfex.Format.nChannels;
    uint32_t sampleRate = wfex.Format.nSamplesPerSec;
    uint16_t bitsPerSample = wfex.Format.wBitsPerSample;
    if (audioFormat == WAVE_FORMAT_EXTENSIBLE && fmtRead >= sizeof(WAVEFORMATEXTENSIBLE))
    {
        if (IsSameGuid(wfex.SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
            audioFormat = WAVE_FORMAT_PCM;
        else if (IsSameGuid(wfex.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
            audioFormat = WAVE_FORMAT_IEEE_FLOAT;
    }

    if (channels == 0 || sampleRate == 0)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Invalid channels/sampleRate in WAV: " + path);
        return false;
    }

    size_t bytesPerSample = bitsPerSample / 8;
    if (bytesPerSample == 0)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Unsupported bitsPerSample in WAV: " + path);
        return false;
    }

    MMCKINFO dataChunk;
    std::memset(&dataChunk, 0, sizeof(dataChunk));
    dataChunk.ckid = mmioFOURCC('d', 'a', 't', 'a');
    if (mmioDescend(hmmio, &dataChunk, &riffChunk, MMIO_FINDCHUNK) != MMSYSERR_NOERROR)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Missing data chunk in WAV: " + path);
        return false;
    }

    size_t dataSize = (size_t)dataChunk.cksize;
    size_t bytesPerFrame = bytesPerSample * channels;
    if (dataSize < bytesPerFrame)
    {
        mmioClose(hmmio, 0);
        ErrorLog("LastStandAudio: Empty data chunk in WAV: " + path);
        return false;
    }

    std::vector<uint8_t> raw(dataSize);
    LONG bytesRead = mmioRead(hmmio, (HPSTR)&raw[0], (LONG)dataSize);
    mmioClose(hmmio, 0);
    if (bytesRead <= 0)
    {
        ErrorLog("LastStandAudio: Failed reading WAV samples: " + path);
        return false;
    }
    if ((size_t)bytesRead < dataSize)
        dataSize = (size_t)bytesRead;

    size_t frameCount = dataSize / bytesPerFrame;
    outClip.sampleRate = sampleRate;
    outClip.frameCount = frameCount;
    outClip.stereoSamples.resize(frameCount * 2);

    const uint8_t* src = &raw[0];
    for (size_t f = 0; f < frameCount; ++f)
    {
        float chSamples[2] = { 0.0f, 0.0f };
        size_t readCh = (channels < 2) ? (size_t)channels : 2;
        for (size_t c = 0; c < readCh; ++c)
        {
            const uint8_t* p = src + f * bytesPerFrame + c * bytesPerSample;
            float val = 0.0f;
            if (audioFormat == 1 && bitsPerSample == 16)
            {
                val = (float)ReadS16LE(p) / 32768.0f;
            }
            else if (audioFormat == 1 && bitsPerSample == 8)
            {
                val = ((float)p[0] - 128.0f) / 128.0f;
            }
            else if (audioFormat == 1 && bitsPerSample == 24)
            {
                int32_t s24 = ((int32_t)p[0]) | ((int32_t)p[1] << 8) | ((int32_t)(int8_t)p[2] << 16);
                val = (float)s24 / 8388608.0f;
            }
            else if (audioFormat == 3 && bitsPerSample == 32)
            {
                std::memcpy(&val, p, sizeof(float));
            }
            chSamples[c] = val;
        }
        if (channels == 1)
            chSamples[1] = chSamples[0];

        outClip.stereoSamples[f * 2 + 0] = chSamples[0];
        outClip.stereoSamples[f * 2 + 1] = chSamples[1];
    }

    return true;
}

struct LastStandAudio::Impl
{
    CRITICAL_SECTION lock;
    bool lockInitialized;
    bool initialized;

    WavClip laughClip;
    WavClip heartbeatClip;
    WavClip droneClip;

    ActiveVoice voices[3];

    HANDLE audioThread;
    HANDLE stopEvent;

    AK_SetRTPCValue_Fn setRtpcFn;
    bool duckingActive;
    float targetFadeGain;
    float currentFadeGain;
    float origMusic;
    float origAmbient;
    float origFootstep;
    float origSfx;
    float origVo;
    float origUi;

    Impl()
        : lockInitialized(false)
        , initialized(false)
        , audioThread(NULL)
        , stopEvent(NULL)
        , setRtpcFn(NULL)
        , duckingActive(false)
        , targetFadeGain(1.0f)
        , currentFadeGain(1.0f)
        , origMusic(1.0f)
        , origAmbient(1.0f)
        , origFootstep(1.0f)
        , origSfx(1.0f)
        , origVo(1.0f)
        , origUi(1.0f)
    {
    }

    void ResolveWwise()
    {
        if (setRtpcFn != NULL)
            return;

        HMODULE hExe = GetModuleHandleA(NULL);
        if (hExe != NULL)
        {
            setRtpcFn = (AK_SetRTPCValue_Fn)GetProcAddress(
                hExe,
                "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KJW4AkCurveInterpolation@@_N@Z");
        }
        if (setRtpcFn == NULL)
            ErrorLog("LastStandAudio: Could not resolve AK::SoundEngine::SetRTPCValue from game executable.");
        else
            DebugLog("LastStandAudio: Resolved AK::SoundEngine::SetRTPCValue.");
    }

    void ApplyWwiseVolumesLocked(float scale)
    {
        if (setRtpcFn == NULL)
            return;

        if (scale < 0.0f) scale = 0.0f;
        if (scale > 1.0f) scale = 1.0f;

        setRtpcFn("User_Volume_Music",       origMusic    * 100.0f * scale, K_AK_INVALID_GAME_OBJECT, 0, K_AK_CURVE_LINEAR, false);
        setRtpcFn("User_Volume_Ambient_SFX", origAmbient  * 100.0f * scale, K_AK_INVALID_GAME_OBJECT, 0, K_AK_CURVE_LINEAR, false);
        setRtpcFn("Footstep_Volume",         origFootstep * 100.0f * scale, K_AK_INVALID_GAME_OBJECT, 0, K_AK_CURVE_LINEAR, false);
        setRtpcFn("User_Volume_SFX",         origSfx      * 100.0f * scale, K_AK_INVALID_GAME_OBJECT, 0, K_AK_CURVE_LINEAR, false);
        setRtpcFn("User_Volume_VO",          origVo       * 100.0f * scale, K_AK_INVALID_GAME_OBJECT, 0, K_AK_CURVE_LINEAR, false);
        setRtpcFn("User_Volume_UI",          origUi       * 100.0f * scale, K_AK_INVALID_GAME_OBJECT, 0, K_AK_CURVE_LINEAR, false);
    }

    void MixFrames(float* outStereo, uint32_t frameCount, uint32_t targetSampleRate)
    {
        if (frameCount == 0 || targetSampleRate == 0)
            return;

        std::memset(outStereo, 0, frameCount * 2 * sizeof(float));

        EnterCriticalSection(&lock);
        float startGain = currentFadeGain;
        float endGain = targetFadeGain;
        currentFadeGain = endGain;
        for (int v = 0; v < 3; ++v)
        {
            ActiveVoice& voice = voices[v];
            if (!voice.active || voice.clip == NULL || voice.clip->frameCount == 0)
                continue;

            const WavClip* clip = voice.clip;
            double step = (double)clip->sampleRate / (double)targetSampleRate;
            for (uint32_t i = 0; i < frameCount; ++i)
            {
                size_t idx0 = (size_t)voice.position;
                if (idx0 >= clip->frameCount)
                {
                    voice.active = false;
                    break;
                }
                size_t idx1 = (idx0 + 1 < clip->frameCount) ? (idx0 + 1) : idx0;
                float frac = (float)(voice.position - (double)idx0);

                float l0 = clip->stereoSamples[idx0 * 2 + 0];
                float r0 = clip->stereoSamples[idx0 * 2 + 1];
                float l1 = clip->stereoSamples[idx1 * 2 + 0];
                float r1 = clip->stereoSamples[idx1 * 2 + 1];

                outStereo[i * 2 + 0] += l0 + (l1 - l0) * frac;
                outStereo[i * 2 + 1] += r0 + (r1 - r0) * frac;

                voice.position += step;
            }
        }
        LeaveCriticalSection(&lock);

        float invFrames = (frameCount > 0) ? (1.0f / (float)frameCount) : 0.0f;
        for (uint32_t f = 0; f < frameCount; ++f)
        {
            float g = startGain + (endGain - startGain) * ((float)f * invFrames);
            float l = outStereo[f * 2 + 0] * g;
            float r = outStereo[f * 2 + 1] * g;
            if (l > 1.0f) l = 1.0f;
            else if (l < -1.0f) l = -1.0f;
            if (r > 1.0f) r = 1.0f;
            else if (r < -1.0f) r = -1.0f;
            outStereo[f * 2 + 0] = l;
            outStereo[f * 2 + 1] = r;
        }
    }

    static DWORD WINAPI AudioThreadProc(LPVOID param)
    {
        Impl* self = (Impl*)param;
        HRESULT coHr = CoInitializeEx(NULL, COINIT_MULTITHREADED);

        bool wasapiOk = false;
        IMMDeviceEnumerator* enumerator = NULL;
        IMMDevice* device = NULL;
        IAudioClient* audioClient = NULL;
        IAudioRenderClient* renderClient = NULL;
        WAVEFORMATEX* mixFormat = NULL;

        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)&enumerator)) && enumerator != NULL)
        {
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) && device != NULL)
            {
                if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&audioClient)) && audioClient != NULL)
                {
                    if (SUCCEEDED(audioClient->GetMixFormat(&mixFormat)) && mixFormat != NULL)
                    {
                        REFERENCE_TIME bufferDur = 1000000; // 100 ms
                        HRESULT initHr = audioClient->Initialize(
                            AUDCLNT_SHAREMODE_SHARED,
                            0,
                            bufferDur,
                            0,
                            mixFormat,
                            &K_LASTSTAND_AUDIO_SESSION_GUID);

                        if (SUCCEEDED(initHr))
                        {
                            UINT32 bufferFrames = 0;
                            audioClient->GetBufferSize(&bufferFrames);
                            if (SUCCEEDED(audioClient->GetService(__uuidof(IAudioRenderClient), (void**)&renderClient)) && renderClient != NULL)
                            {
                                bool isFloat = false;
                                bool isPcm16 = false;
                                if (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && mixFormat->wBitsPerSample == 32)
                                    isFloat = true;
                                else if (mixFormat->wFormatTag == WAVE_FORMAT_PCM && mixFormat->wBitsPerSample == 16)
                                    isPcm16 = true;
                                else if (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFormat->cbSize >= 22)
                                {
                                    WAVEFORMATEXTENSIBLE* ext = (WAVEFORMATEXTENSIBLE*)mixFormat;
                                    if (IsSameGuid(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && mixFormat->wBitsPerSample == 32)
                                        isFloat = true;
                                    else if (IsSameGuid(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && mixFormat->wBitsPerSample == 16)
                                        isPcm16 = true;
                                }

                                if ((isFloat || isPcm16) && bufferFrames > 0)
                                {
                                    wasapiOk = true;
                                    audioClient->Start();

                                    std::vector<float> tempMix;
                                    while (WaitForSingleObject(self->stopEvent, 10) == WAIT_TIMEOUT)
                                    {
                                        UINT32 padding = 0;
                                        if (FAILED(audioClient->GetCurrentPadding(&padding)))
                                            break;
                                        UINT32 avail = (bufferFrames > padding) ? (bufferFrames - padding) : 0;
                                        if (avail == 0)
                                            continue;

                                        BYTE* data = NULL;
                                        if (FAILED(renderClient->GetBuffer(avail, &data)) || data == NULL)
                                            continue;

                                        tempMix.resize(avail * 2);
                                        self->MixFrames(&tempMix[0], avail, mixFormat->nSamplesPerSec);

                                        WORD outCh = mixFormat->nChannels;
                                        if (isFloat)
                                        {
                                            float* dst = (float*)data;
                                            for (UINT32 f = 0; f < avail; ++f)
                                            {
                                                float l = tempMix[f * 2 + 0];
                                                float r = tempMix[f * 2 + 1];
                                                if (outCh == 1)
                                                {
                                                    dst[f] = 0.5f * (l + r);
                                                }
                                                else
                                                {
                                                    dst[f * outCh + 0] = l;
                                                    dst[f * outCh + 1] = r;
                                                    for (WORD c = 2; c < outCh; ++c)
                                                        dst[f * outCh + c] = 0.0f;
                                                }
                                            }
                                        }
                                        else
                                        {
                                            int16_t* dst = (int16_t*)data;
                                            for (UINT32 f = 0; f < avail; ++f)
                                            {
                                                float l = tempMix[f * 2 + 0];
                                                float r = tempMix[f * 2 + 1];
                                                if (outCh == 1)
                                                {
                                                    dst[f] = (int16_t)(0.5f * (l + r) * 32767.0f);
                                                }
                                                else
                                                {
                                                    dst[f * outCh + 0] = (int16_t)(l * 32767.0f);
                                                    dst[f * outCh + 1] = (int16_t)(r * 32767.0f);
                                                    for (WORD c = 2; c < outCh; ++c)
                                                        dst[f * outCh + c] = 0;
                                                }
                                            }
                                        }
                                        renderClient->ReleaseBuffer(avail, 0);
                                    }

                                    audioClient->Stop();
                                }
                            }
                        }
                    }
                }
            }
        }

        if (renderClient) renderClient->Release();
        if (mixFormat) CoTaskMemFree(mixFormat);
        if (audioClient) audioClient->Release();
        if (device) device->Release();
        if (enumerator) enumerator->Release();

        // Fallback to waveOut if WASAPI could not initialize
        if (!wasapiOk)
        {
            WAVEFORMATEX wf;
            std::memset(&wf, 0, sizeof(wf));
            wf.wFormatTag = WAVE_FORMAT_PCM;
            wf.nChannels = 2;
            wf.nSamplesPerSec = 44100;
            wf.wBitsPerSample = 16;
            wf.nBlockAlign = 4;
            wf.nAvgBytesPerSec = 44100 * 4;

            HWAVEOUT hWaveOut = NULL;
            if (waveOutOpen(&hWaveOut, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR && hWaveOut != NULL)
            {
                const UINT32 chunkFrames = 1024;
                const int numBufs = 3;
                WAVEHDR hdrs[numBufs];
                std::vector<int16_t> pcmBufs[numBufs];
                std::vector<float> mixBuf(chunkFrames * 2);

                for (int b = 0; b < numBufs; ++b)
                {
                    pcmBufs[b].assign(chunkFrames * 2, 0);
                    std::memset(&hdrs[b], 0, sizeof(WAVEHDR));
                    hdrs[b].lpData = (LPSTR)&pcmBufs[b][0];
                    hdrs[b].dwBufferLength = (DWORD)(chunkFrames * 4);
                    waveOutPrepareHeader(hWaveOut, &hdrs[b], sizeof(WAVEHDR));
                    hdrs[b].dwFlags |= WHDR_DONE;
                }

                while (WaitForSingleObject(self->stopEvent, 10) == WAIT_TIMEOUT)
                {
                    for (int b = 0; b < numBufs; ++b)
                    {
                        if (hdrs[b].dwFlags & WHDR_DONE)
                        {
                            self->MixFrames(&mixBuf[0], chunkFrames, 44100);
                            for (UINT32 s = 0; s < chunkFrames * 2; ++s)
                                pcmBufs[b][s] = (int16_t)(mixBuf[s] * 32767.0f);
                            waveOutWrite(hWaveOut, &hdrs[b], sizeof(WAVEHDR));
                        }
                    }
                }

                waveOutReset(hWaveOut);
                for (int b = 0; b < numBufs; ++b)
                    waveOutUnprepareHeader(hWaveOut, &hdrs[b], sizeof(WAVEHDR));
                waveOutClose(hWaveOut);
            }
        }

        if (SUCCEEDED(coHr))
            CoUninitialize();
        return 0;
    }
};

LastStandAudio::LastStandAudio()
{
    m_impl = new Impl();
}

LastStandAudio::~LastStandAudio()
{
    Shutdown();
    delete m_impl;
    m_impl = NULL;
}

bool LastStandAudio::Init(const std::string& assetsDir)
{
    if (m_impl->initialized)
        return true;

    InitializeCriticalSection(&m_impl->lock);
    m_impl->lockInitialized = true;

    std::string sep = (!assetsDir.empty() && (assetsDir[assetsDir.size() - 1] == '\\' || assetsDir[assetsDir.size() - 1] == '/')) ? "" : "\\";
    bool ok = true;
    ok &= LoadWavFile(assetsDir + sep + "observerlaugh.wav", m_impl->laughClip);
    ok &= LoadWavFile(assetsDir + sep + "laststandheartbeat.wav", m_impl->heartbeatClip);
    ok &= LoadWavFile(assetsDir + sep + "laststanddrone.wav", m_impl->droneClip);

    m_impl->ResolveWwise();

    m_impl->stopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (m_impl->stopEvent != NULL)
    {
        m_impl->audioThread = CreateThread(NULL, 0, Impl::AudioThreadProc, m_impl, 0, NULL);
    }

    m_impl->initialized = true;
    DebugLog(std::string("LastStandAudio initialized (assets ok=") + (ok ? "true" : "false") + ")");
    return ok;
}

void LastStandAudio::Shutdown()
{
    if (m_impl == NULL)
        return;

    if (m_impl->stopEvent != NULL)
    {
        SetEvent(m_impl->stopEvent);
    }
    if (m_impl->audioThread != NULL)
    {
        WaitForSingleObject(m_impl->audioThread, 2000);
        CloseHandle(m_impl->audioThread);
        m_impl->audioThread = NULL;
    }
    if (m_impl->stopEvent != NULL)
    {
        CloseHandle(m_impl->stopEvent);
        m_impl->stopEvent = NULL;
    }

    if (m_impl->lockInitialized)
    {
        EnterCriticalSection(&m_impl->lock);
        if (m_impl->duckingActive)
        {
            m_impl->ApplyWwiseVolumesLocked(1.0f);
            m_impl->duckingActive = false;
        }
        m_impl->targetFadeGain = 1.0f;
        m_impl->currentFadeGain = 1.0f;
        LeaveCriticalSection(&m_impl->lock);
        DeleteCriticalSection(&m_impl->lock);
        m_impl->lockInitialized = false;
    }

    m_impl->initialized = false;
}

void LastStandAudio::TriggerDuckAndInitialSounds()
{
    if (!m_impl->initialized)
        return;

    EnterCriticalSection(&m_impl->lock);
    m_impl->ResolveWwise();

    // Only snapshot original user volume settings if not currently ducking
    if (!m_impl->duckingActive)
    {
        if (options != NULL)
        {
            m_impl->origMusic    = options->musicVolume;
            m_impl->origAmbient  = options->ambientVolume;
            m_impl->origFootstep = options->footstepVolume;
            m_impl->origSfx      = options->sfxVolume;
            m_impl->origVo       = options->voVolume;
            m_impl->origUi       = options->uiVolume;
        }
        else
        {
            m_impl->origMusic = 1.0f;
            m_impl->origAmbient = 1.0f;
            m_impl->origFootstep = 1.0f;
            m_impl->origSfx = 1.0f;
            m_impl->origVo = 1.0f;
            m_impl->origUi = 1.0f;
        }
        m_impl->duckingActive = true;
    }

    m_impl->targetFadeGain = K_VOLUME_FADE_MIN;
    m_impl->currentFadeGain = K_VOLUME_FADE_MIN;
    m_impl->ApplyWwiseVolumesLocked(K_VOLUME_FADE_MIN);

    m_impl->voices[0].clip = &m_impl->laughClip;
    m_impl->voices[0].position = 0.0;
    m_impl->voices[0].active = (m_impl->laughClip.frameCount > 0);

    m_impl->voices[1].clip = &m_impl->heartbeatClip;
    m_impl->voices[1].position = 0.0;
    m_impl->voices[1].active = (m_impl->heartbeatClip.frameCount > 0);

    m_impl->voices[2].active = false;
    LeaveCriticalSection(&m_impl->lock);
}

void LastStandAudio::PlayDrone()
{
    if (!m_impl->initialized)
        return;

    EnterCriticalSection(&m_impl->lock);
    m_impl->voices[2].clip = &m_impl->droneClip;
    m_impl->voices[2].position = 0.0;
    m_impl->voices[2].active = (m_impl->droneClip.frameCount > 0);
    LeaveCriticalSection(&m_impl->lock);
}

void LastStandAudio::UpdateDucking(float elapsedSec)
{
    if (!m_impl->initialized)
        return;

    EnterCriticalSection(&m_impl->lock);
    if (!m_impl->duckingActive)
    {
        LeaveCriticalSection(&m_impl->lock);
        return;
    }

    float t = elapsedSec / K_VOLUME_FADE_DURATION;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    // Smoothstep S-curve from 10% -> 100%; squared perceptual gain for linear PCM WAVs
    float smooth = t * t * (3.0f - 2.0f * t);
    float wwiseScale = K_VOLUME_FADE_MIN + (1.0f - K_VOLUME_FADE_MIN) * smooth;
    float pcmGain = K_VOLUME_FADE_MIN + (1.0f - K_VOLUME_FADE_MIN) * (smooth * smooth);
    m_impl->targetFadeGain = pcmGain;
    m_impl->ApplyWwiseVolumesLocked(wwiseScale);

    if (elapsedSec >= K_VOLUME_FADE_DURATION)
    {
        m_impl->targetFadeGain = 1.0f;
        m_impl->ApplyWwiseVolumesLocked(1.0f);
        m_impl->duckingActive = false;
    }
    LeaveCriticalSection(&m_impl->lock);
}

void LastStandAudio::CancelAndRestore()
{
    if (!m_impl->initialized)
        return;

    EnterCriticalSection(&m_impl->lock);
    for (int v = 0; v < 3; ++v)
        m_impl->voices[v].active = false;
    m_impl->targetFadeGain = 1.0f;
    m_impl->currentFadeGain = 1.0f;
    if (m_impl->duckingActive)
    {
        m_impl->ApplyWwiseVolumesLocked(1.0f);
        m_impl->duckingActive = false;
    }
    LeaveCriticalSection(&m_impl->lock);
}
