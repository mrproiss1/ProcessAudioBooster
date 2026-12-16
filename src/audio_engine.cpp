#include "audio_engine.h"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::FtmBase;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

namespace {

class LoopbackActivationHandler final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IActivateAudioInterfaceCompletionHandler> {
public:
    explicit LoopbackActivationHandler(HANDLE completedEvent) : completedEvent_(completedEvent) {}

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        if (operation) {
            HRESULT hrActivate = E_FAIL;
            ComPtr<IUnknown> punk;
            if (SUCCEEDED(operation->GetActivateResult(&hrActivate, &punk)) && SUCCEEDED(hrActivate) && punk) {
                punk.As(&audioClient_);
                activateResult_ = audioClient_ ? S_OK : E_NOINTERFACE;
            } else {
                activateResult_ = FAILED(hrActivate) ? hrActivate : E_FAIL;
            }
        }
        SetEvent(completedEvent_);
        return S_OK;
    }

    HRESULT Result() const { return activateResult_; }
    ComPtr<IAudioClient> Client() const { return audioClient_; }

private:
    HANDLE completedEvent_ = nullptr;
    HRESULT activateResult_ = E_FAIL;
    ComPtr<IAudioClient> audioClient_;
};

class FloatRingBuffer {
public:
    void Reset(size_t capacitySamples) {
        buffer_.assign(capacitySamples, 0.0f);
        readPos_ = 0;
        writePos_ = 0;
        size_ = 0;
    }

    size_t Size() const { return size_; }
    size_t Capacity() const { return buffer_.size(); }

    void Push(const float* data, size_t count) {
        const size_t cap = buffer_.size();
        if (cap == 0 || count == 0) {
            return;
        }
        if (count >= cap) {
            data += (count - cap);
            count = cap;
            readPos_ = 0;
            writePos_ = 0;
            size_ = 0;
        }
        const size_t overflow = (size_ + count > cap) ? (size_ + count - cap) : 0;
        if (overflow > 0) {
            readPos_ = (readPos_ + overflow) % cap;
            size_ -= overflow;
        }

        const size_t firstChunk = std::min(count, cap - writePos_);
        std::memcpy(buffer_.data() + writePos_, data, firstChunk * sizeof(float));
        const size_t secondChunk = count - firstChunk;
        if (secondChunk > 0) {
            std::memcpy(buffer_.data(), data + firstChunk, secondChunk * sizeof(float));
        }
        writePos_ = (writePos_ + count) % cap;
        size_ += count;
    }

    void PushSilence(size_t count) {
        const size_t cap = buffer_.size();
        if (cap == 0 || count == 0) {
            return;
        }
        if (count >= cap) {
            std::fill(buffer_.begin(), buffer_.end(), 0.0f);
            readPos_ = 0;
            writePos_ = 0;
            size_ = cap;
            return;
        }
        const size_t overflow = (size_ + count > cap) ? (size_ + count - cap) : 0;
        if (overflow > 0) {
            readPos_ = (readPos_ + overflow) % cap;
            size_ -= overflow;
        }

        const size_t firstChunk = std::min(count, cap - writePos_);
        std::fill_n(buffer_.data() + writePos_, firstChunk, 0.0f);
        const size_t secondChunk = count - firstChunk;
        if (secondChunk > 0) {
            std::fill_n(buffer_.data(), secondChunk, 0.0f);
        }
        writePos_ = (writePos_ + count) % cap;
        size_ += count;
    }

    size_t Pop(float* out, size_t count) {
        const size_t toRead = std::min(count, size_);
        const size_t cap = buffer_.size();
        const size_t firstChunk = std::min(toRead, cap - readPos_);
        std::memcpy(out, buffer_.data() + readPos_, firstChunk * sizeof(float));
        const size_t secondChunk = toRead - firstChunk;
        if (secondChunk > 0) {
            std::memcpy(out + firstChunk, buffer_.data(), secondChunk * sizeof(float));
        }
        readPos_ = (readPos_ + toRead) % cap;
        size_ -= toRead;
        return toRead;
    }

    void DropOldest(size_t count) {
        const size_t toDrop = std::min(count, size_);
        readPos_ = (readPos_ + toDrop) % buffer_.size();
        size_ -= toDrop;
    }

private:
    std::vector<float> buffer_;
    size_t readPos_ = 0;
    size_t writePos_ = 0;
    size_t size_ = 0;
};

inline float SoftClipSample(float x, float gain) {
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    const float y = x * gain;
    constexpr float kThreshold = 0.85f;
    constexpr float kHeadroom = 1.0f - kThreshold;
    const float absY = std::fabs(y);
    if (absY <= kThreshold) {
        return y;
    }
    const float excess = (absY - kThreshold) / kHeadroom;
    const float shaped = kThreshold + kHeadroom * std::tanh(excess);
    return (y < 0.0f) ? -shaped : shaped;
}

bool IsFloatFormat(const WAVEFORMATEX* fmt) {
    if (!fmt) {
        return false;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) {
        return true;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && fmt->wBitsPerSample == 32;
    }
    return false;
}

HRESULT ActivateProcessLoopbackClient(DWORD targetPid, ComPtr<IAudioClient>& outClient) {
    HANDLE completedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completedEvent) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = targetPid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT activateParams{};
    activateParams.vt = VT_BLOB;
    activateParams.blob.cbSize = sizeof(params);
    activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    auto handler = Make<LoopbackActivationHandler>(completedEvent);
    ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
    HRESULT hr = ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient),
        &activateParams,
        handler.Get(),
        &asyncOp);

    if (SUCCEEDED(hr)) {
        WaitForSingleObject(completedEvent, 5000);
        hr = handler->Result();
        if (SUCCEEDED(hr)) {
            outClient = handler->Client();
        }
    }

    CloseHandle(completedEvent);
    return hr;
}

}  // namespace

AudioEngine::~AudioEngine() {
    Stop();
}

bool AudioEngine::Start(DWORD targetPid, float compensationGain) {
    Stop();
    if (targetPid == 0) {
        return false;
    }

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE initEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_ || !initEvent) {
        if (initEvent) {
            CloseHandle(initEvent);
        }
        Stop();
        return false;
    }

    compensationGain_.store(std::max(compensationGain, 1.0f), std::memory_order_release);
    initOk_.store(false, std::memory_order_release);
    targetPid_.store(targetPid, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&AudioEngine::AudioThreadMain, this, targetPid, initEvent);

    WaitForSingleObject(initEvent, 5000);
    CloseHandle(initEvent);

    if (!initOk_.load(std::memory_order_acquire)) {
        Stop();
        return false;
    }
    return true;
}

void AudioEngine::Stop() {
    running_.store(false, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    targetPid_.store(0, std::memory_order_release);
}

void AudioEngine::SetGain(float gain) {
    gain_.store(std::clamp(gain, 0.0f, 10.0f), std::memory_order_release);
}

void AudioEngine::AudioThreadMain(DWORD targetPid, HANDLE initEvent) {
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    HANDLE captureEvent = nullptr;
    HANDLE renderEvent = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;
    bool signaledInit = false;

    auto signalInit = [&](bool ok) {
        if (!signaledInit) {
            initOk_.store(ok, std::memory_order_release);
            SetEvent(initEvent);
            signaledInit = true;
        }
    };

    auto cleanup = [&]() {
        signalInit(false);
        if (mixFormat) {
            CoTaskMemFree(mixFormat);
            mixFormat = nullptr;
        }
        if (captureEvent) {
            CloseHandle(captureEvent);
            captureEvent = nullptr;
        }
        if (renderEvent) {
            CloseHandle(renderEvent);
            renderEvent = nullptr;
        }
        if (mmcssHandle) {
            AvRevertMmThreadCharacteristics(mmcssHandle);
            mmcssHandle = nullptr;
        }
        if (SUCCEEDED(coHr)) {
            CoUninitialize();
        }
        running_.store(false, std::memory_order_release);
    };

    ComPtr<IMMDeviceEnumerator> deviceEnum;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&deviceEnum)))) {
        cleanup();
        return;
    }

    ComPtr<IMMDevice> renderDevice;
    if (FAILED(deviceEnum->GetDefaultAudioEndpoint(eRender, eConsole, &renderDevice))) {
        cleanup();
        return;
    }

    ComPtr<IAudioClient> renderAudioClient;
    if (FAILED(renderDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &renderAudioClient))) {
        cleanup();
        return;
    }

    if (FAILED(renderAudioClient->GetMixFormat(&mixFormat)) || !IsFloatFormat(mixFormat)) {
        cleanup();
        return;
    }

    ComPtr<IAudioClient> captureAudioClient;
    if (FAILED(ActivateProcessLoopbackClient(targetPid, captureAudioClient)) || !captureAudioClient) {
        cleanup();
        return;
    }

    constexpr REFERENCE_TIME kBufferDuration = 200000;  // 20 ms
    if (FAILED(captureAudioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            kBufferDuration,
            0,
            mixFormat,
            nullptr))) {
        cleanup();
        return;
    }

    if (FAILED(renderAudioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            kBufferDuration,
            0,
            mixFormat,
            nullptr))) {
        cleanup();
        return;
    }

    captureEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    renderEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!captureEvent || !renderEvent) {
        cleanup();
        return;
    }

    if (FAILED(captureAudioClient->SetEventHandle(captureEvent)) ||
        FAILED(renderAudioClient->SetEventHandle(renderEvent))) {
        cleanup();
        return;
    }

    ComPtr<IAudioCaptureClient> captureClient;
    ComPtr<IAudioRenderClient> renderClient;
    if (FAILED(captureAudioClient->GetService(IID_PPV_ARGS(&captureClient))) ||
        FAILED(renderAudioClient->GetService(IID_PPV_ARGS(&renderClient)))) {
        cleanup();
        return;
    }

    UINT32 renderBufferFrames = 0;
    if (FAILED(renderAudioClient->GetBufferSize(&renderBufferFrames)) || renderBufferFrames == 0) {
        cleanup();
        return;
    }

    const UINT32 channels = mixFormat->nChannels;
    const UINT32 sampleRate = mixFormat->nSamplesPerSec;

    FloatRingBuffer ring;
    ring.Reset(static_cast<size_t>(sampleRate) * channels / 2);  // 500 ms capacity
    const size_t maxBufferedSamples = static_cast<size_t>(sampleRate) * channels * 60 / 1000;  // 60 ms cap

    std::vector<float> scratch(static_cast<size_t>(renderBufferFrames) * channels);

    // Smooth 60ms fade-in ramp to prevent any startup click or volume transient.
    const size_t fadeInSamples = static_cast<size_t>(sampleRate) * channels * 60 / 1000;
    const size_t guardHoldSamples = static_cast<size_t>(sampleRate) * channels * 150 / 1000;
    size_t processedSamples = 0;
    size_t guardMuteRemaining = 0;

    if (FAILED(captureAudioClient->Start()) || FAILED(renderAudioClient->Start())) {
        cleanup();
        return;
    }

    signalInit(true);
    HANDLE waitHandles[3] = {stopEvent_, captureEvent, renderEvent};

    while (running_.load(std::memory_order_acquire)) {
        const DWORD waitResult = WaitForMultipleObjects(3, waitHandles, FALSE, 50);
        if (waitResult == WAIT_OBJECT_0) {
            break;
        }

        // Drain all available capture packets.
        UINT32 packetLength = 0;
        HRESULT hrLoop = S_OK;
        while (SUCCEEDED(hrLoop = captureClient->GetNextPacketSize(&packetLength)) && packetLength > 0) {
            BYTE* data = nullptr;
            UINT32 framesAvailable = 0;
            DWORD flags = 0;
            hrLoop = captureClient->GetBuffer(&data, &framesAvailable, &flags, nullptr, nullptr);
            if (FAILED(hrLoop)) {
                break;
            }

            const size_t sampleCount = static_cast<size_t>(framesAvailable) * channels;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                ring.PushSilence(sampleCount);
            } else {
                const float comp = compensationGain_.load(std::memory_order_relaxed);
                const float gain = gain_.load(std::memory_order_relaxed) * comp;
                const float* in = reinterpret_cast<const float*>(data);

                // Safety guard: when source session is attenuated to 1% (comp == 100x),
                // raw input samples cannot exceed ~0.011. If Spotify resets its session
                // volume or opens a new un-attenuated session, rawPeak jumps above 0.025.
                // Immediately suppress output so 100x gain never blasts, and trigger re-attenuation.
                float rawPeak = 0.0f;
                if (comp > 1.5f) {
                    for (size_t i = 0; i < sampleCount; ++i) {
                        const float a = std::fabs(in[i]);
                        if (a > rawPeak) {
                            rawPeak = a;
                        }
                    }
                }

                if (comp > 1.5f && rawPeak > 0.025f) {
                    reattenuateRequested_.store(true, std::memory_order_release);
                    guardMuteRemaining = guardHoldSamples;
                    processedSamples = 0;
                    ring.PushSilence(sampleCount);
                } else if (guardMuteRemaining > 0) {
                    guardMuteRemaining = (sampleCount >= guardMuteRemaining) ? 0 : (guardMuteRemaining - sampleCount);
                    ring.PushSilence(sampleCount);
                } else {
                    if (scratch.size() < sampleCount) {
                        scratch.resize(sampleCount);
                    }
                    for (size_t i = 0; i < sampleCount; ++i) {
                        float ramp = 1.0f;
                        if (processedSamples < fadeInSamples) {
                            ramp = static_cast<float>(processedSamples) / static_cast<float>(fadeInSamples);
                            ++processedSamples;
                        }
                        scratch[i] = SoftClipSample(in[i], gain * ramp);
                    }
                    ring.Push(scratch.data(), sampleCount);
                }
            }

            captureClient->ReleaseBuffer(framesAvailable);
        }

        if (hrLoop == AUDCLNT_E_DEVICE_INVALIDATED || hrLoop == AUDCLNT_E_SERVICE_NOT_RUNNING) {
            break;
        }

        // Bound latency against clock drift.
        if (ring.Size() > maxBufferedSamples) {
            ring.DropOldest(ring.Size() - maxBufferedSamples);
        }

        // Feed render endpoint.
        UINT32 paddingFrames = 0;
        hrLoop = renderAudioClient->GetCurrentPadding(&paddingFrames);
        if (hrLoop == AUDCLNT_E_DEVICE_INVALIDATED || hrLoop == AUDCLNT_E_SERVICE_NOT_RUNNING) {
            break;
        }
        if (SUCCEEDED(hrLoop)) {
            const UINT32 framesFree = (renderBufferFrames > paddingFrames) ? (renderBufferFrames - paddingFrames) : 0;
            if (framesFree > 0) {
                BYTE* renderData = nullptr;
                hrLoop = renderClient->GetBuffer(framesFree, &renderData);
                if (hrLoop == AUDCLNT_E_DEVICE_INVALIDATED || hrLoop == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                    break;
                }
                if (SUCCEEDED(hrLoop) && renderData) {
                    const size_t neededSamples = static_cast<size_t>(framesFree) * channels;
                    float* out = reinterpret_cast<float*>(renderData);
                    const size_t popped = ring.Pop(out, neededSamples);
                    if (popped < neededSamples) {
                        std::fill(out + popped, out + neededSamples, 0.0f);
                    }
                    renderClient->ReleaseBuffer(framesFree, (popped == 0) ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
                }
            }
        }
    }

    captureAudioClient->Stop();
    renderAudioClient->Stop();
    cleanup();
}
