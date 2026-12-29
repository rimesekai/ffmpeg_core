# Changelog

本文档记录 `rimesekai/ffmpeg_core` 维护分支相对于上游 `lifegpc/ffmpeg_core` 的核心修复与变更。

## [v1.1.1.0-wasapi-fix] - 2026-12-30 (`master`)

### Added
- **WASAPI 独占 24-bit Packed DAC 回退协商**（`src/wasapi.cpp`、`src/wasapi.h`）：在 `32-bit` 与 `24-in-32` 之后、回落 `16-bit` 之前增加 `{24, 24}` 24-bit packed PCM 协商，使用设备打开时预分配的 `pack_buf` 实现零回调分配打包输出。
- **WASAPI 硬件尾缓冲排空检测**（`src/wasapi.h`、`src/wasapi.cpp`、`src/output.c`、`src/loop.c`、`src/core.cpp`）：新增 `is_wasapi_drained` / `wasapi_update_drain_state`，EOF 后等待硬件缓冲播完再停止设备，避免曲尾截断。
- **纯音量调节零内存分配直出**（`src/filter.c`、`src/output.c`、`src/core.cpp`）：仅调整音量（无变速/EQ/混响）时绕过 `libavfilter`，在 `SDL_callback` 中直接原地执行全采样格式（`U8`/`S16`/`S32`/`S64`/`FLT`/`DBL`）线性缩放。
- **现代化多平台 CI**（`.github/workflows/CI.yaml`、`scripts/ci_setup_msvc_deps.py`）：新增 Windows MSVC x64（FFmpeg `5.0.1` & `7.1.1` 矩阵 + `dumpbin` 导出/依赖校验）、Windows MinGW x64（FFmpeg `7.1.1`）与 Linux x64（`ubuntu-24.04`）自动化构建。

### Fixed
- **WASAPI 独占模式重构**（`src/wasapi.cpp`）：统一标准 Event-Driven 事件驱动模式，完善 `AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED` / `AUDCLNT_E_INVALID_DEVICE_PERIOD` 重试与 `SetEventHandle()` 绑定，启用 MMCSS `"Pro Audio"` 实时音频线程与线程 COM 生命周期管理，移除 `Sleep(1)` 轮询线程 `wasapi_loop2`。
- **WASAPI 热插拔与线程安全**（`src/wasapi.cpp`、`src/position_data.c`）：热插拔重建时加锁清理 `position_data`、重置 `filters_buffer_offset` 并重建缓冲与重采样器；跨线程状态改用 `Interlocked*` 原子操作，原子发布 `WASAPIHandle`，修复 `free_WASAPIHandle` 句柄泄漏，完善 `AUDCLNT_E_DEVICE_IN_USE` / `AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED` 诊断与 `AUDCLNT_E_SERVICE_NOT_RUNNING` 恢复触发。
- **`SDL_callback` 杂音与边界修复**（`src/output.c`）：修复 3 处 `memset` 越界/清零缺陷（含音量非 100% 时覆盖头部有效音频与漏乘声道数问题），修正 `U8` 静音填充值 `0x80`，并在复杂滤镜下支持 `buffer` 耗尽后继续排空 `filters_buffer`。
- **解码器与重采样器 EOF 尾帧排空**（`src/decode.c`、`src/filter.c`、`src/loop.c`）：EOF 时发送 `NULL` 包排空解码器并通过 `swr_convert(..., NULL, 0)` 排空重采样器，修复滤镜图重复发送 `NULL` 及 Seek 并发竞态。
- **核心生命周期与接口 Bug**（`src/core.h`、`src/core.cpp`、`src/loop.c`）：
  - 修复 `free_music_handle` Windows 线程/互斥量句柄泄漏及退出时与热插拔重建的 UAF 竞态。
  - 修复 `ffmpeg_core_settings_set_wasapi_min_buffer_time` 成功时返回 `0` 的错误（改为返回 `1`）。
  - 修复 `src/loop.c` 重试次数比较方向写反（`<` 改为 `>=`）与 `reopen_file` 中漏调 `av_packet_unref` 的内存泄漏。
  - 修复 `ffmpeg_core_get_bits` / `ffmpeg_core_info_get_bits` 在 `bits_per_raw_sample <= 0` 时返回 `0 bit` 的问题，回退至 `av_get_bytes_per_sample(fmt) * 8`。

### Changed
- **构建脚本 FFmpeg 版本锁定**（`scripts/build_ffmpeg_msvc-x64.sh`、`scripts/build_ffmpeg_mingw-x64.sh`）：默认拉取标签从不稳定 HEAD 锁定为 `n7.1.1`（支持通过 `FFMPEG_TAG` 覆盖）。
- **项目文档重写**（`README.md`）：移除上游过时警告，全面补充修复清单、MusicPlayer2 安装与 ABI 兼容说明、分支表及 MSVC/Linux 构建指南。

---

## [v1.0.0.1-wasapi-fix] - 2026-12-09 (`patch/v1.0.0.1-wasapi-fix`)

基于上游 `lifegpc/ffmpeg_core` `v1.0.0.1` 的精简兼容补丁版本，与原版其余 11 个依赖 DLL 100% ABI 兼容：
- 修复 WASAPI 独占模式高采样率对齐重试导致的倍速/瞬跳切歌（统一 Event-Driven 事件驱动模式）。
- 消除独占模式电流声与爆音（启用 MMCSS `"Pro Audio"`、按 `frame_count` 整块填充、修复 `SDL_callback` 3 处 `memset` 缺陷）。
- 优化独占模式 32-bit / 24-in-32 PCM 格式协商，并修复 `free_WASAPIHandle` 线程/事件句柄泄漏。
