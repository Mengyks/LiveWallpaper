// ============================================================================
//  host/audio_bus —— 系统音频频谱总线（Step 3）
//
//  独立采集线程（COM MTA）：
//    IMMDeviceEnumerator::GetDefaultAudioEndpoint(eRender, eConsole)
//      → IAudioClient::Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 200ms)
//      → IAudioCaptureClient 轮询读取系统输出混音 → 各声道平均降混为单声道
//      → 线性重采样到 48kHz → 2048 点环形缓冲
//      → 每约 33ms（≈30Hz）：Hann 窗 + 2048 点 FFT → 128 个对数频段（20Hz~16kHz）
//      → dB 映射到 [0,1]（-60dB..0dB）+ 下降平滑 → 发布最近一帧
//
//  主线程（App 的 16ms 渲染定时器）调 TakeFrame() 取“自上次之后的新帧”，
//  再交给 Player::OnAudioFrame → WebPlayer 以协议 v2 audio 事件推给有 system-audio
//  权限且已 ready、未暂停的页面。采集线程不阻塞主线程，也不调用任何播放器/WebView2 接口。
//
//  细节：
//    - 静音/无数据：loopback 空闲时按流逝时间补零，频谱随平滑衰减到接近 0；
//      无默认输出设备/初始化失败：线程每秒重试并持续发布全 0 帧（页面仍按 30Hz 收到）。
//    - 默认设备切换/设备失效：每秒检查默认输出设备 ID，变化或 AUDCLNT_E_DEVICE_INVALIDATED
//      时释放并重建采集会话。
//    - 独占模式（AUDCLNT_SHAREMODE_EXCLUSIVE）的音频不经过 loopback（系统限制，文档注明）。
// ============================================================================

#pragma once

#include "core/host_state.h"

#include <memory>

namespace lwp::host {

class AudioBus
{
public:
    AudioBus();
    ~AudioBus();

    AudioBus(const AudioBus&) = delete;
    AudioBus& operator=(const AudioBus&) = delete;

    // 启动采集线程（幂等）；线程内初始化设备失败会每秒重试，不阻塞调用方
    bool Start();
    // 停止并等待采集线程退出（幂等）
    void Stop();

    // 主线程轮询：采集线程发布了新帧则拷贝最新 128 段频谱并返回 true（约 30Hz）
    bool TakeFrame(core::AudioFrame& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lwp::host
