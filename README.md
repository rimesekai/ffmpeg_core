# ffmpeg_core（WASAPI 独占修复与维护分支）

本仓库是 [`lifegpc/ffmpeg_core`](https://github.com/lifegpc/ffmpeg_core)（[MusicPlayer2](https://github.com/zhongyang219/MusicPlayer2) 的 FFmpeg / SDL 音频播放内核）的积极维护与修复分支。

针对上游停更后在 Windows 平台遗留的 **WASAPI 独占模式倍速跳歌、电流爆音、尾音截断、DAC 兼容性及核心资源泄漏** 等问题，本分支对 WASAPI 输出链路、实时音频回调管线与核心生命周期进行了系统性重构与加固，并同步现代化了跨平台构建与 GitHub Actions CI。

> 详细版本变更记录见 [CHANGELOG.md](CHANGELOG.md)。

---

## 核心修复与改进

### 1. WASAPI 独占模式重构与音质优化
- **标准 Event-Driven 事件驱动独占模式**（`src/wasapi.cpp`）：彻底移除原版带 `Sleep(1)` 轮询的 `wasapi_loop2`，独占模式统一走标准事件回调，每次按固定 `frame_count` 整块填充（不再调用独占模式下行为不一致的 `GetCurrentPadding()`），并在启动播放前预填充静音帧。
- **对齐与周期重试修复**（`src/wasapi.cpp`）：修复 `AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED` 与 `AUDCLNT_E_INVALID_DEVICE_PERIOD` 重试逻辑，重试后无条件绑定 `SetEventHandle()`，解决高采样率（如 192 kHz）外置 USB DAC / 小尾巴播放时**倍速瞬跳切歌**的问题。
- **MMCSS `"Pro Audio"` 实时音频线程**（`src/wasapi.cpp`）：为 `wasapi_loop` 启用 MMCSS `"Pro Audio"` 实时音频调度优先级并规范线程内 `CoInitializeEx` / `CoUninitialize` 生命周期，消除 USB DAC 缓冲欠载引发的破音与卡顿。
- **高位深原生 PCM 协商（含 24-bit Packed DAC 兼容）**（`src/wasapi.cpp`、`src/wasapi.h`）：独占模式下优先在音源原生采样率与声道数下依次协商 **`32-bit` → `24-in-32` → `24-bit packed`**（最后才回落至 `16-bit`），避免 24-bit 无损音源过早降级；针对仅支持 24-bit packed（3 字节/采样）的 USB DAC，在打开设备时一次性分配可复用 `pack_buf` 实现回调零堆分配，按小端序提取 `int32_t` 高 3 字节（MSB）直出硬件缓冲。
- **热插拔恢复与线程安全加固**（`src/wasapi.cpp`、`src/position_data.c`）：设备热插拔或音频服务重启（`AUDCLNT_E_SERVICE_NOT_RUNNING` 等）触发 `reinit_wasapi_output` 时，在锁保护下清空 `position_data`、重置 `filters_buffer_offset` 并重建缓冲与重采样器，防止进度条异常跳变；跨线程共享状态改用原子操作（`Interlocked*`），`WASAPIHandle` 在 `mutex3` 下原子发布，修复 `free_WASAPIHandle` 线程/事件句柄泄漏，并补充 `AUDCLNT_E_DEVICE_IN_USE` / `AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED` 清晰报错。
- **尾缓冲排空不掐尾**（`src/wasapi.h`、`src/wasapi.cpp`、`src/output.c`）：新增 `is_wasapi_drained` / `wasapi_update_drain_state` 机制，曲目 EOF 且 FIFO 读空后等待硬件双缓冲/环形缓冲完整播完（独占模式 `2 × frame_count`，共享模式 `frame_count`）再停止音频客户端，避免曲尾被提前截断。

### 2. 实时音频管线与核心稳定性修复
- **`SDL_callback` 3 处 `memset` 杂音修复**（`src/output.c`）：修复音量非 100% 时缓冲不足从头部 `memset(stream, 0, len - le)` 覆盖有效音频引发的**电流声/爆音**，以及另两处补零漏乘声道数的问题；同时正确处理 `U8` 无符号格式静音值（`0x80`）。
- **纯音量调节零内存分配直出**（`src/filter.c`、`src/output.c`、`src/core.cpp`）：仅调节音量（未开启变速、均衡器或混响）时，`need_filters()` 不再创建 `libavfilter` 滤镜图，改为在 `SDL_callback` 中直接原地执行零堆分配线性缩放（完整支持 `U8`/`S16`/`S32`/`S64`/`FLT`/`DBL` 溢出防护与限幅，音量读写采用原子操作同步）；同时在 `ffmpeg_core_set_volume` 中免除无滤镜图时的等待开销。
- **解码器、重采样器与滤镜图 EOF 尾帧排空**（`src/decode.c`、`src/filter.c`、`src/output.c`、`src/loop.c`）：`av_read_frame` 到达 `AVERROR_EOF` 后，先向解码器发送 `NULL` 包排空缓冲帧，再通过 `swr_convert(..., NULL, 0)` 排空重采样器残留采样；复杂滤镜（混响 / 变速 / 均衡器）路径在 `buffer` 耗尽后继续排空 `filters_buffer`，并避免重复发送 `NULL` 与并发 Seek 竞态。
- **Windows 线程句柄泄漏与退出竞态修复**（`src/core.h`、`src/core.cpp`）：将 `stoping` 提升为独立 `volatile` 标志，在 `free_music_handle` 中先通过 `WaitForSingleObject` 等待解码与滤镜线程退出并 `CloseHandle` 释放全部线程及互斥量句柄，再关闭 WASAPI 设备，消除退出时与热插拔重建的 UAF 竞态。
- **核心接口与异常恢复 Bug 修复**：
  - 修复 `ffmpeg_core_settings_set_wasapi_min_buffer_time` 设置成功后错误返回 `0` 的问题（改为返回 `1`）（`src/core.cpp`）。
  - 修复 `src/loop.c` 断线重连次数判断条件写反的问题（`<` 修正为 `>=`，使 `max_retry_count` 生效，`-1` 为无限重试）以及 `reopen_file` 跳帧循环中漏调 `av_packet_unref` 导致的包内存泄漏。
  - 修复 `ffmpeg_core_get_bits` / `ffmpeg_core_info_get_bits` 在 `bits_per_raw_sample <= 0` 时返回 `0 bit` 的问题，自动回退至 `av_get_bytes_per_sample(fmt) * 8`（正确显示 WAV / Opus / AAC / 浮点音轨位深）（`src/core.cpp`）。

### 3. 构建与 CI 现代化
- **GitHub Actions 升级**（`.github/workflows/CI.yaml`）：移除已下线的 `windows-2019` 运行器，全部 Actions 升级至 `actions/checkout@v4`、`actions/cache@v4`、`actions/upload-artifact@v4`，覆盖三大目标平台：
  - **Windows MSVC x64 (`ENABLE_WASAPI=ON`, `ENABLE_SDL2=ON`, `RelWithDebInfo`)**：双 FFmpeg 版本矩阵（**FFmpeg `5.0.1`** 覆盖 `OLD_CHANNEL_LAYOUT` 与 MusicPlayer2 既有依赖兼容，**FFmpeg `7.1.1`** 覆盖 `NEW_CHANNEL_LAYOUT`），通过零依赖脚本 `scripts/ci_setup_msvc_deps.py` 自动拉取并缓存固定版本的 `GyanD/codexffmpeg`、`SDL2 2.28.5 VC-devel` 与 MSVC 编译的 `u-config v0.35.0`（`pkg-config.exe`），并在产物打包前自动执行 `dumpbin /dependents` 与 `dumpbin /exports` 校验。
  - **Windows MinGW x64 (`ENABLE_WASAPI=ON`, `ENABLE_SDL2=ON`, `Release`)**：基于 `windows-2022` + MSYS2 `MINGW64` 与固定 FFmpeg `7.1.1` 导入库构建。
  - **Linux x64 (`ubuntu-24.04`, GCC, `ENABLE_SDL2=ON`, `Release`)**：持续验证 POSIX / 非 WASAPI 构建（`ffmpeg_core.so`）。
- **源码编译脚本版本锁定**（`scripts/build_ffmpeg_msvc-x64.sh`、`scripts/build_ffmpeg_mingw-x64.sh`）：默认 FFmpeg 标签从不稳定的主线 HEAD 锁定为 `n7.1.1`（可通过环境变量 `FFMPEG_TAG` 覆写）。

---

## MusicPlayer2 用户快速安装指南

1. 前往本仓库 [Releases](https://github.com/rimesekai/ffmpeg_core/releases) 页面下载最新正式版（推荐 [`v1.1.1.0-wasapi-fix`](https://github.com/rimesekai/ffmpeg_core/releases/tag/v1.1.1.0-wasapi-fix)）对应架构（Windows x64）的发布包：
   - **单文件替换包（`*.dll.zip`）**：仅包含基于 FFmpeg 5.0.1 编译的 `ffmpeg_core.dll`。适合目录中已安装原版 `v1.0.0.1`（FFmpeg 5.0）依赖 DLL 的用户——先完全关闭 MusicPlayer2，解压覆盖 `MusicPlayer2.exe` 同级目录下的 `ffmpeg_core.dll` 即可。
   - **FFmpeg 5.0 轻量完整包（`*.full.7z`）**：包含 `ffmpeg_core.dll` 及 11 个原版 FFmpeg 5.0 / SDL2 轻量运行库（共 12 个 DLL）。适合首次启用 FFmpeg 内核的绝大多数用户——关闭 MusicPlayer2 后，将压缩包内全部 DLL 解压至 `MusicPlayer2.exe` 同级目录。
   - **FFmpeg 7.1.1 现代解码器全量包（`*.ff7.full.7z`）**：包含基于 FFmpeg 7.1.1 编译的 `ffmpeg_core.dll` 及全套 FFmpeg 7.1.1 / SDL2 2.28.5 运行库（共 10 个 DLL）。如之前装过旧版 FFmpeg 5.0 依赖，请先清理旧的 `av*-59.dll`、`avutil-57.dll`、`avfilter-8.dll`、`swresample-4.dll` 等文件后再解压覆盖。
2. 重新启动 MusicPlayer2，进入 **「选项设置 → 播放设置」**：
   - 将播放内核切换为 **`FFMPEG`**；
   - 按需勾选 **`启用 WASAPI`** 及 **`启用独占模式`**。

### 与原版 `v1.0.0.1` 的 ABI 兼容性说明
- **C API / ABI 100% 向后兼容**：当前 `master`（`v1.1.1.0`）在 Windows 平台完整保留原版 `v1.0.0.1` 的全部 **55 个导出符号**，仅增量新增 4 个扩展接口（共 59 个导出符号）；`MusicPlayer2` 仅校验内核版本 `> 1.0.0.0`（无上限限制），可直接加载。
- **依赖 DLL 版本匹配注意**：仅替换单个 `ffmpeg_core.dll` 时，需确保其链接的 FFmpeg 主版本号与 `MusicPlayer2.exe` 同级目录中现有的依赖库一致：
  - 搭配原版 `v1.0.0.1` 随附的 FFmpeg 5.0 依赖库（`avformat-59.dll` / `avcodec-59.dll` / `avutil-57.dll` 等）时，请选用 **FFmpeg 5.0.1 构建版**（或 [`v1.0.0.1-wasapi-fix`](https://github.com/rimesekai/ffmpeg_core/releases/tag/v1.0.0.1-wasapi-fix)）。
  - 使用 **FFmpeg 7.1.1 构建版**（链接 `avformat-61.dll` / `avcodec-61.dll` / `avutil-59.dll` 等）时，请成套替换同版本的 FFmpeg 7.x 依赖 DLL。

---

## 分支说明

| 分支 | 定位与说明 |
| :--- | :--- |
| `master` | **当前积极维护主线**（版本 `1.1.1.0`，对应 [`v1.1.1.0-wasapi-fix`](https://github.com/rimesekai/ffmpeg_core/releases/tag/v1.1.1.0-wasapi-fix) Release），包含全部 WASAPI 独占重构、核心播放与音频管线修复、以及现代化 CI。 |
| `patch/v1.0.0.1-wasapi-fix` | 基于上游 `v1.0.0.1` 的精简兼容补丁分支，对应 [`v1.0.0.1-wasapi-fix`](https://github.com/rimesekai/ffmpeg_core/releases/tag/v1.0.0.1-wasapi-fix) Release，面向只需原版 `v1.0.0.1` 单文件热替换的用户。 |
| `fix/wasapi-exclusive` | 面向原上游 PR [`lifegpc/ffmpeg_core#4`](https://github.com/lifegpc/ffmpeg_core/pull/4) 保留的干净修复分支。 |

---

## CMake 选项与编译指南

### CMake 选项

| 选项 | 描述 | 默认值 |
| :---: | :--- | :---: |
| `ENABLE_WASAPI` | 启用 Windows WASAPI 音频输出支持（仅 Windows 生效） | `OFF` |
| `ENABLE_SDL2` | 强制启用 SDL2（与 `ENABLE_SDL3` 互斥） | `OFF` |
| `ENABLE_SDL3` | 强制启用 SDL3（均未开启时优先自动查找 SDL3，未找到则回退至 SDL2） | `OFF` |

### 第三方依赖与 FFmpeg 要求

#### 必需依赖
- **FFmpeg 开发库**（兼容 FFmpeg 5.0 至 7.1；通过 `pkg-config` 查找，请确保正确配置环境变量 `PKG_CONFIG_PATH` 与 CMake 选项 `CMAKE_PREFIX_PATH`），包含：
  - `libavutil`（≥ 56）
  - `libavcodec`（≥ 58）
  - `libavformat`（≥ 58）
  - `libavdevice`（≥ 58）
  - `libavfilter`（≥ 7）
  - `libswresample`（≥ 4）
- **SDL2** 或 **SDL3** 开发库
- **Pthreads**（非 Windows 平台必需）

#### FFmpeg 功能要求
- 需链接任意 TLS 库（如 `gnutls` / `openssl`）以支持 HTTPS 流媒体播放。
- 需链接 `libcdio`（`libcdio-paranoia`）以支持 CD 音轨播放（注：部分官网预编译版本即使链接了 `libcdio` 也可能无法正常工作）。

#### `libavfilter` 最小滤镜清单
以下滤镜在核心中被使用到，其余滤镜可按需裁剪以减小体积：
- `volume`：用于复杂滤镜链下的音量调节（纯音量调节已由 `SDL_callback` 零分配直出处理）
- `atempo`：用于变速调节
- `equalizer`：用于均衡器
- `aresample`：用于音频格式自动转换
- `aecho`：用于混响效果

### Windows MSVC + CMake + Ninja 快速编译

编译前需准备 **Visual Studio 2022（含 C++ 桌面开发与 CMake/Ninja）**、**Python 3** 与 **7-Zip (`7z`)**。

1. **克隆仓库（务必包含子模块 `utils`）**：
   ```bat
   git clone --recurse-submodules https://github.com/rimesekai/ffmpeg_core.git
   cd ffmpeg_core
   ```

2. **在 `x64 Native Tools Command Prompt for VS 2022` 中一键准备依赖**（可选 `--ffmpeg-version 5.0.1` 或 `7.1.1`）：
   ```bat
   python scripts\ci_setup_msvc_deps.py --ffmpeg-version 5.0.1 --prefix clib --work-dir cbuild
   ```

3. **使用 CMake + Ninja 配置、编译并安装**：
   ```bat
   set PREFIX=%CD%\clib
   set PATH=%PREFIX%\bin;%PATH%
   set PKG_CONFIG_PATH=%PREFIX%\lib\pkgconfig

   cmake -S . -B build -G Ninja ^
     -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
     -DCMAKE_PREFIX_PATH=%PREFIX% ^
     -DCMAKE_INSTALL_PREFIX=%CD%\dist ^
     -DPKG_CONFIG_EXECUTABLE=%PREFIX%\bin\pkg-config.exe ^
     -DENABLE_WASAPI=ON ^
     -DENABLE_SDL2=ON

   cmake --build build --parallel
   cmake --install build
   ```
   > 如偏好 Visual Studio 工程生成器，可将 `-G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo` 替换为 `-G "Visual Studio 17 2022" -A x64`，并在 `--build` 与 `--install` 时传入 `--config RelWithDebInfo`。编译产物（`ffmpeg_core.dll`、`ffmpeg_core.pdb` 及头文件）将安装至 `dist\` 目录。

### Linux (GCC) 快速编译

```bash
git clone --recurse-submodules https://github.com/rimesekai/ffmpeg_core.git
cd ffmpeg_core

# Ubuntu / Debian 依赖示例
sudo apt-get install -y build-essential cmake pkg-config \
  libavformat-dev libavcodec-dev libavdevice-dev \
  libavutil-dev libavfilter-dev libswresample-dev libsdl2-dev

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$(pwd)/dist" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DENABLE_SDL2=ON

cmake --build build -j"$(nproc)"
cmake --install build
```

---

## 开源协议与致谢

- 本项目遵循 **GNU General Public License v3.0 (GPL-3.0)** 开源协议，详见 [LICENSE](LICENSE)。
- 衷心感谢上游项目 [`lifegpc/ffmpeg_core`](https://github.com/lifegpc/ffmpeg_core) 与 [`zhongyang219/MusicPlayer2`](https://github.com/zhongyang219/MusicPlayer2) 及其所有贡献者。
