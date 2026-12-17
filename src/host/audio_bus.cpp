// ============================================================================
//  host/audio_bus 实现
//
//  阅读顺序：
//    AudioBus::Start/Stop/TakeFrame → Impl::WorkerMain
//      ├─ InitCapture / ReleaseCapture / DefaultDeviceChanged（WASAPI 会话管理）
//      ├─ ProcessPacket → DownmixFrame → FeedResampler → PushSample（采集/重采样）
//      └─ ComputeAndPublish（Hann 窗 + FFT + 128 段对数频段 + dB 归一化/平滑）
// ============================================================================

#include "host/audio_bus.h"

#include "common/log.h"
#include "common/text.h"

#include <windows.h>
#include <objbase.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace lwp::host {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;

// 原地基 2 FFT（正向，输入长度必须是 2 的幂）
void Fft(std::vector<std::complex<float>>& a)
{
    const std::size_t n = a.size();
    // 位反转重排
    for (std::size_t i = 1, j = 0; i < n; ++i)
    {
        std::size_t bit = n >> 1;
        while (j & bit)
        {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j)
        {
            std::swap(a[i], a[j]);
        }
    }
    // 蝶形运算（Cooley-Tukey）
    for (std::size_t len = 2; len <= n; len <<= 1)
    {
        const double angle = -kTwoPi / static_cast<double>(len);
        const std::complex<float> wLen(static_cast<float>(std::cos(angle)),
                                       static_cast<float>(std::sin(angle)));
        for (std::size_t i = 0; i < n; i += len)
        {
            std::complex<float> w(1.0f, 0.0f);
            for (std::size_t j = 0; j < len / 2; ++j)
            {
                const std::complex<float> u = a[i + j];
                const std::complex<float> v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wLen;
            }
        }
    }
}

}  // namespace

struct AudioBus::Impl
{
    static constexpr int kFftSize = 2048;
    static constexpr double kTargetRate = 48000.0;  // 重采样后的统一采样率
    static constexpr double kMinFreq = 20.0;
    static constexpr double kMaxFreq = 16000.0;
    static constexpr auto kLoopInterval = std::chrono::milliseconds(5);
    static constexpr auto kPublishInterval = std::chrono::milliseconds(30);  // 约 30Hz（实测约 29-30 帧/秒）

    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex frameMutex;
    core::AudioFrame latestFrame;
    std::atomic<std::uint64_t> sequence{0};
    std::uint64_t lastTakenSequence = 0;  // 仅主线程（TakeFrame）访问

    // ---- 采集会话（仅采集线程访问）----
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;
    std::wstring deviceId;
    double mixRate = 48000.0;
    int mixChannels = 2;
    int mixBits = 32;
    int mixBlockAlign = 8;
    bool mixFloat = true;
    bool captureReady = false;

    // ---- 重采样 / 频谱状态（仅采集线程访问）----
    double resampleStep = 1.0;       // 输入采样率 / 48000
    double resampleFrac = 0.0;       // 下一个输出样本在 [prev, cur] 中的位置 0..1
    float resamplePrev = 0.0f;
    bool resampleHasPrev = false;
    std::array<float, kFftSize> sampleRing{};
    std::size_t sampleWrite = 0;     // 下一个写入位置（写满后即最旧样本位置）
    std::array<float, kFftSize> window{};
    std::array<int, core::kAudioBandCount> bandLo{};
    std::array<int, core::kAudioBandCount> bandHi{};
    std::array<float, core::kAudioBandCount> smoothed{};

    ULONGLONG lastDeviceCheck = 0;
    ULONGLONG lastInitWarn = 0;
    std::chrono::steady_clock::time_point lastPublishTime{};
    std::chrono::steady_clock::time_point lastLoopTime{};

    Impl()
    {
        // Hann 窗
        for (int i = 0; i < kFftSize; ++i)
        {
            window[static_cast<std::size_t>(i)] =
                0.5f - 0.5f * std::cos(static_cast<float>(kTwoPi) * static_cast<float>(i) /
                                       static_cast<float>(kFftSize - 1));
        }
        // 128 个对数频段的 FFT bin 范围（20Hz~16kHz；bin 宽度 = 48000/2048 ≈ 23.4Hz）
        const double ratio = kMaxFreq / kMinFreq;
        for (std::size_t band = 0; band < core::kAudioBandCount; ++band)
        {
            const double f0 = kMinFreq * std::pow(ratio, static_cast<double>(band) /
                                                             static_cast<double>(core::kAudioBandCount));
            const double f1 = kMinFreq * std::pow(ratio, static_cast<double>(band + 1) /
                                                             static_cast<double>(core::kAudioBandCount));
            int lo = static_cast<int>(std::lround(f0 * kFftSize / kTargetRate));
            int hi = static_cast<int>(std::lround(f1 * kFftSize / kTargetRate));
            lo = std::clamp(lo, 1, kFftSize / 2 - 1);
            hi = std::clamp(hi, lo, kFftSize / 2 - 1);
            bandLo[band] = lo;
            bandHi[band] = hi;
        }
    }

    // 初始化/读取失败的日志节流（10 秒最多一条，避免设备缺失时刷屏）
    void LogInitWarn(const char* what, unsigned hr)
    {
        const ULONGLONG now = GetTickCount64();
        if (now - lastInitWarn >= 10000)
        {
            lastInitWarn = now;
            log::Warn("AudioBus：{}（hr=0x{:08X}），稍后重试", what, hr);
        }
    }

    void ReleaseCapture()
    {
        if (client)
        {
            client->Stop();
        }
        if (capture)
        {
            capture->Release();
            capture = nullptr;
        }
        if (client)
        {
            client->Release();
            client = nullptr;
        }
        if (device)
        {
            device->Release();
            device = nullptr;
        }
        if (mixFormat)
        {
            CoTaskMemFree(mixFormat);
            mixFormat = nullptr;
        }
        captureReady = false;
        deviceId.clear();
    }

    // 打开默认渲染设备的 WASAPI loopback 会话（失败返回 false，调用方 1 秒后重试）
    bool InitCapture()
    {
        ReleaseCapture();
        if (!enumerator)
        {
            const HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                __uuidof(IMMDeviceEnumerator),
                                                reinterpret_cast<void**>(&enumerator));
            if (FAILED(hr) || !enumerator)
            {
                enumerator = nullptr;
                LogInitWarn("创建音频设备枚举器失败", static_cast<unsigned>(hr));
                return false;
            }
        }

        IMMDevice* dev = nullptr;
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (FAILED(hr) || !dev)
        {
            LogInitWarn("获取默认音频输出设备失败", static_cast<unsigned>(hr));
            return false;
        }

        IAudioClient* audioClient = nullptr;
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&audioClient));
        if (FAILED(hr) || !audioClient)
        {
            LogInitWarn("激活 IAudioClient 失败", static_cast<unsigned>(hr));
            dev->Release();
            return false;
        }

        WAVEFORMATEX* format = nullptr;
        hr = audioClient->GetMixFormat(&format);
        if (FAILED(hr) || !format)
        {
            LogInitWarn("获取设备混音格式失败", static_cast<unsigned>(hr));
            audioClient->Release();
            dev->Release();
            return false;
        }

        // 共享模式 loopback：200ms 缓冲（单位 100ns）；格式固定用系统混音格式
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                     2000000, 0, format, nullptr);
        if (FAILED(hr))
        {
            LogInitWarn("初始化 WASAPI 回环采集失败", static_cast<unsigned>(hr));
            CoTaskMemFree(format);
            audioClient->Release();
            dev->Release();
            return false;
        }

        IAudioCaptureClient* captureClient = nullptr;
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient),
                                     reinterpret_cast<void**>(&captureClient));
        if (FAILED(hr) || !captureClient)
        {
            LogInitWarn("获取 IAudioCaptureClient 失败", static_cast<unsigned>(hr));
            CoTaskMemFree(format);
            audioClient->Release();
            dev->Release();
            return false;
        }

        hr = audioClient->Start();
        if (FAILED(hr))
        {
            LogInitWarn("启动音频回环采集失败", static_cast<unsigned>(hr));
            captureClient->Release();
            CoTaskMemFree(format);
            audioClient->Release();
            dev->Release();
            return false;
        }

        // 全部成功，提交到成员
        device = dev;
        client = audioClient;
        capture = captureClient;
        mixFormat = format;
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id)
        {
            deviceId = id;
            CoTaskMemFree(id);
        }
        else
        {
            deviceId = L"?";
        }
        mixRate = mixFormat->nSamplesPerSec > 0 ? static_cast<double>(mixFormat->nSamplesPerSec)
                                                : 48000.0;
        mixChannels = std::max(1, static_cast<int>(mixFormat->nChannels));
        mixBits = mixFormat->wBitsPerSample;
        mixBlockAlign = mixFormat->nBlockAlign > 0 ? mixFormat->nBlockAlign
                                                    : (mixBits / 8) * mixChannels;
        // 系统共享混音格式几乎总是 IEEE float32（可为 WAVE_FORMAT_EXTENSIBLE）
        mixFloat = (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
                   (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixBits == 32);

        resampleStep = mixRate / kTargetRate;
        resampleFrac = 0.0;
        resamplePrev = 0.0f;
        resampleHasPrev = false;
        sampleRing.fill(0.0f);
        sampleWrite = 0;
        smoothed.fill(0.0f);
        captureReady = true;
        log::Info("AudioBus：开始采集系统音频（{}，{} Hz，{} 声道，{} bit {}）→ 48kHz 单声道 → "
                  "2048 点 FFT / 128 段频谱",
                  text::WideToUtf8(deviceId), static_cast<int>(mixRate), mixChannels, mixBits,
                  mixFloat ? "float" : "PCM");
        return true;
    }

    // 默认输出设备是否已经变化/失效（每秒检查一次）
    bool DefaultDeviceChanged()
    {
        if (!enumerator)
        {
            return true;
        }
        IMMDevice* dev = nullptr;
        const HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (FAILED(hr) || !dev)
        {
            return true;
        }
        LPWSTR id = nullptr;
        bool changed = true;
        if (SUCCEEDED(dev->GetId(&id)) && id)
        {
            changed = (deviceId != id);
            CoTaskMemFree(id);
        }
        dev->Release();
        return changed;
    }

    // 把一帧输入（各声道）平均降混为单声道浮点（-1..1）
    float DownmixFrame(const BYTE* frame) const
    {
        float sum = 0.0f;
        if (mixFloat)
        {
            const float* samples = reinterpret_cast<const float*>(frame);
            for (int ch = 0; ch < mixChannels; ++ch)
            {
                sum += samples[ch];
            }
            return sum / static_cast<float>(mixChannels);
        }
        if (mixBits == 16)
        {
            const std::int16_t* samples = reinterpret_cast<const std::int16_t*>(frame);
            for (int ch = 0; ch < mixChannels; ++ch)
            {
                sum += static_cast<float>(samples[ch]) / 32768.0f;
            }
            return sum / static_cast<float>(mixChannels);
        }
        if (mixBits == 24)
        {
            for (int ch = 0; ch < mixChannels; ++ch)
            {
                const BYTE* bytes = frame + ch * 3;
                std::int32_t value = static_cast<std::int32_t>(bytes[0]) |
                                     (static_cast<std::int32_t>(bytes[1]) << 8) |
                                     (static_cast<std::int32_t>(bytes[2]) << 16);
                if (value & 0x800000)
                {
                    value |= ~0xFFFFFF;  // 符号扩展
                }
                sum += static_cast<float>(value) / 8388608.0f;
            }
            return sum / static_cast<float>(mixChannels);
        }
        if (mixBits == 32)
        {
            const std::int32_t* samples = reinterpret_cast<const std::int32_t*>(frame);
            for (int ch = 0; ch < mixChannels; ++ch)
            {
                sum += static_cast<float>(samples[ch]) / 2147483648.0f;
            }
            return sum / static_cast<float>(mixChannels);
        }
        return 0.0f;
    }

    // 写入一个 48kHz 单声道样本到环形缓冲（覆盖最旧样本）
    void PushSample(float sample)
    {
        sampleRing[sampleWrite] = sample;
        sampleWrite = (sampleWrite + 1) % kFftSize;
    }

    // 流式线性重采样：输入样本率 mixRate → 输出 48kHz
    void FeedResampler(float sample)
    {
        if (!resampleHasPrev)
        {
            resamplePrev = sample;
            resampleHasPrev = true;
            resampleFrac = 0.0;
            return;
        }
        while (resampleFrac <= 1.0)
        {
            const float t = static_cast<float>(resampleFrac);
            PushSample(resamplePrev + (sample - resamplePrev) * t);
            resampleFrac += resampleStep;
        }
        resampleFrac -= 1.0;
        resamplePrev = sample;
    }

    void ProcessPacket(const BYTE* data, UINT32 frames, bool silent)
    {
        for (UINT32 i = 0; i < frames; ++i)
        {
            float mono = 0.0f;
            if (!silent && data)
            {
                const BYTE* frame =
                    data + static_cast<std::size_t>(i) * static_cast<std::size_t>(mixBlockAlign);
                mono = DownmixFrame(frame);
            }
            FeedResampler(mono);
        }
    }

    void PublishFrame(const core::AudioFrame& frame)
    {
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            latestFrame = frame;
        }
        sequence.fetch_add(1, std::memory_order_release);
    }

    // 对环形缓冲里最近 2048 个采样做 Hann 窗 + FFT → 128 段频谱 → 归一化/平滑 → 发布
    void ComputeAndPublish(std::chrono::steady_clock::time_point now)
    {
        std::vector<std::complex<float>> fft(static_cast<std::size_t>(kFftSize));
        for (int i = 0; i < kFftSize; ++i)
        {
            const std::size_t index =
                (sampleWrite + static_cast<std::size_t>(i)) % static_cast<std::size_t>(kFftSize);
            fft[static_cast<std::size_t>(i)] =
                std::complex<float>(sampleRing[index] * window[static_cast<std::size_t>(i)], 0.0f);
        }
        Fft(fft);

        // Hann 窗相干增益 ≈ N/2；正弦幅度 A 的峰值 |X| ≈ A*N/4 → 幅度 A = 4*|X|/N
        const float amplitudeScale = 4.0f / static_cast<float>(kFftSize);
        core::AudioFrame frame;
        for (std::size_t band = 0; band < core::kAudioBandCount; ++band)
        {
            float peak = 0.0f;
            for (int bin = bandLo[band]; bin <= bandHi[band]; ++bin)
            {
                const float magnitude =
                    std::abs(fft[static_cast<std::size_t>(bin)]) * amplitudeScale;
                peak = std::max(peak, magnitude);
            }
            // dB 映射：-60dB..0dB → 0..1（静音/极小声归 0）
            const float db = 20.0f * std::log10(std::max(peak, 1e-6f));
            float norm = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
            // 平滑：上升立即跟随，下降按 0.65/帧衰减（30Hz 下约 1 秒归零）
            smoothed[band] = std::max(norm, smoothed[band] * 0.65f);
            if (smoothed[band] < 0.002f)
            {
                smoothed[band] = 0.0f;
            }
            frame.bands[band] = smoothed[band];
        }
        PublishFrame(frame);
        lastPublishTime = now;
    }

    void WorkerMain()
    {
        const bool comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        auto nextInitTry = std::chrono::steady_clock::now();
        lastPublishTime = std::chrono::steady_clock::now();
        lastLoopTime = lastPublishTime;

        while (!stop.load())
        {
            const auto loopStart = std::chrono::steady_clock::now();

            // 1) 采集会话未就绪：每秒尝试初始化；期间持续发布全 0 帧（约 30Hz）
            if (!captureReady)
            {
                if (loopStart >= nextInitTry)
                {
                    if (InitCapture())
                    {
                        lastDeviceCheck = GetTickCount64();
                        lastLoopTime = loopStart;
                    }
                    else
                    {
                        nextInitTry = loopStart + std::chrono::seconds(1);
                    }
                }
                if (!captureReady)
                {
                    if (loopStart - lastPublishTime >= kPublishInterval)
                    {
                        core::AudioFrame zeros;
                        PublishFrame(zeros);
                        lastPublishTime = loopStart;
                    }
                    std::this_thread::sleep_for(kLoopInterval);
                    continue;
                }
            }

            // 2) 每秒检查默认输出设备是否切换（切换/拔出时重建采集）
            if (GetTickCount64() - lastDeviceCheck >= 1000)
            {
                lastDeviceCheck = GetTickCount64();
                if (DefaultDeviceChanged())
                {
                    log::Info("AudioBus：默认输出设备变化，重建音频采集");
                    ReleaseCapture();
                    nextInitTry = loopStart;
                    continue;
                }
            }

            // 3) 读取 loopback 数据包
            bool gotData = false;
            for (int guard = 0; guard < 32 && capture; ++guard)
            {
                UINT32 frames = 0;
                DWORD flags = 0;
                BYTE* data = nullptr;
                UINT64 devicePosition = 0;
                UINT64 qpcPosition = 0;
                const HRESULT hr = capture->GetBuffer(&data, &frames, &flags, &devicePosition,
                                                      &qpcPosition);
                if (hr == AUDCLNT_S_BUFFER_EMPTY)
                {
                    break;  // 当前没有新数据
                }
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED)
                {
                    log::Info("AudioBus：音频设备失效，重建音频采集");
                    ReleaseCapture();
                    break;
                }
                if (FAILED(hr))
                {
                    LogInitWarn("读取音频回环数据失败", static_cast<unsigned>(hr));
                    ReleaseCapture();
                    break;
                }
                if (frames == 0)
                {
                    capture->ReleaseBuffer(0);
                    break;
                }
                gotData = true;
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                ProcessPacket(data, frames, silent);
                capture->ReleaseBuffer(frames);
            }
            if (!captureReady)
            {
                std::this_thread::sleep_for(kLoopInterval);
                continue;
            }

            // 4) 设备空闲时 loopback 可能不再返回数据：按流逝时间补零，让频谱衰减到 0
            if (!gotData)
            {
                const auto now = std::chrono::steady_clock::now();
                const double elapsed = std::chrono::duration<double>(now - lastLoopTime).count();
                lastLoopTime = now;
                if (elapsed > 0.05)
                {
                    const std::size_t zeros = static_cast<std::size_t>(
                        std::clamp(elapsed, 0.0, 0.2) * kTargetRate);
                    resampleHasPrev = false;  // 静音间隙后重置重采样插值
                    for (std::size_t i = 0; i < zeros; ++i)
                    {
                        PushSample(0.0f);
                    }
                }
            }
            else
            {
                lastLoopTime = std::chrono::steady_clock::now();
            }

            // 5) 约 30Hz 发布频谱
            const auto now = std::chrono::steady_clock::now();
            if (now - lastPublishTime >= kPublishInterval)
            {
                ComputeAndPublish(now);
            }

            // 6) 约 10ms 轮询节奏（发现停止请求也足够快）
            const auto elapsed = std::chrono::steady_clock::now() - loopStart;
            if (elapsed < kLoopInterval)
            {
                std::this_thread::sleep_for(kLoopInterval - elapsed);
            }
        }

        ReleaseCapture();
        if (enumerator)
        {
            enumerator->Release();
            enumerator = nullptr;
        }
        if (comInitialized)
        {
            CoUninitialize();
        }
    }
};

AudioBus::AudioBus() : impl_(std::make_unique<Impl>()) {}

AudioBus::~AudioBus()
{
    Stop();
}

bool AudioBus::Start()
{
    if (!impl_)
    {
        return false;
    }
    if (impl_->thread.joinable())
    {
        return true;  // 幂等
    }
    impl_->stop.store(false);
    impl_->lastTakenSequence = 0;
    try
    {
        impl_->thread = std::thread([this]() { impl_->WorkerMain(); });
    }
    catch (const std::system_error& e)
    {
        log::Error("AudioBus：创建采集线程失败：{}", e.what());
        return false;
    }
    log::Info("AudioBus：采集线程已启动（WASAPI loopback → 128 段频谱，约 30Hz）");
    return true;
}

void AudioBus::Stop()
{
    if (!impl_)
    {
        return;
    }
    if (impl_->thread.joinable())
    {
        impl_->stop.store(true);
        impl_->thread.join();
        log::Info("AudioBus：采集线程已停止");
    }
}

bool AudioBus::TakeFrame(core::AudioFrame& out)
{
    if (!impl_)
    {
        return false;
    }
    const std::uint64_t seq = impl_->sequence.load(std::memory_order_acquire);
    if (seq == impl_->lastTakenSequence)
    {
        return false;  // 没有新帧
    }
    impl_->lastTakenSequence = seq;
    std::lock_guard<std::mutex> lock(impl_->frameMutex);
    out = impl_->latestFrame;
    return true;
}

}  // namespace lwp::host
