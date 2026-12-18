# demo-video

默认壁纸包（`type: web`，由 WebView2 播放）。

- `wallpaper.json`：壁纸包清单（入口 `index.html`，必需文件 `video.mp4`，无权限）。
- `index.html`：全屏循环播放 `<video>`，`object-fit: cover` 铺满显示器；接入 JS 事件协议 v1（`ready`/`state`/`error`）。
- `video.mp4`：本地测试视频，**不入库**（见根目录 `.gitignore`），需自行放置。

请在此目录放入一个 H.264 编码的 MP4 视频并命名为 `video.mp4`（建议 1080p/4K、10–30 秒、可循环；H.264 兼容性最好，HEVC 取决于系统解码器/Edge 支持）。缺少 `video.mp4` 时清单校验失败，程序回退清屏色演示动画。

如果要测试 mpv 视频播放器（`type: video`），新建一个目录放入视频并在同目录写 `wallpaper.json`：

```json
{
  "version": 1,
  "id": "my-video",
  "title": "我的视频壁纸",
  "type": "video",
  "entry": "video.mp4",
  "arguments": { "loop": true, "muted": true }
}
```

然后运行 `build\bin\LiveWallpaper.exe --wallpaper <该目录>`（或直接 `--wallpaper <视频文件>`）。
