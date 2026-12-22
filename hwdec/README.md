# PrlFixerDecoder：给 Parallels 虚拟显卡补上 H.264“硬件解码”入口

## 问题

云原神客户端启动时会探测显卡是否支持 D3D11 视频解码。Parallels 的 D3D11 用户态驱动（`prl_umdd10x64.dll`）报告的解码器数量是 0，所以客户端判定设备不支持，直接退出。

## 做法

`PrlFixerDecoder.dll` 是一个代理 UMD（用户态驱动），夹在 D3D11 运行时和 Parallels 驱动之间：

- **其余调用原样转发**：绘制、纹理、着色器、Present 等调用，直接交给 Parallels 原来的函数。
- **视频函数表**：在里面加入一个 H.264 VLD 解码器。客户端把它当成硬件解码器使用，实际解码在 CPU 上完成，用的是本项目自带、静态链接进来的 FFmpeg 5.1.6（ARM64EC，只含 H.264 解码器）。解码完的画面写入客户端提供的 NV12 纹理。
- **只对云原神生效**：只有 `Genshin Impact Cloud.exe` 能看到这个解码器，其他程序和原来完全一样。
- **不改原驱动**：Parallels 的文件一个都不动，内核驱动（KMD）也不动，不需要测试签名。
- **编译格式**：ARM64EC。代理本身原生运行，加载到 x64 进程里也没问题。

## 已验证

| 测试 | 结果 |
|---|---|
| 640×360 Baseline | 60/60 帧与软件解码逐位一致 |
| 1280×720 Main（含 B 帧） | 90/90 帧逐位一致 |
| 1952×1062 High（云原神的分辨率） | 180/180 帧逐位一致，每帧解码 6.2 ms、上传 0.4 ms |
| 同上，纹理池为 DECODER\|SHADER_RESOURCE | 180/180 帧逐位一致 |
| 普通 D3D11 渲染（着色器、绘制、回读） | 装不装代理，结果完全相同 |

云原神国际服客户端（`Genshin Impact Cloud.exe`）已实际登录并进入游戏，画面正常。

**尚未验证**：国服云原神客户端。

## 安装

用项目根目录的安装器 `PrlFixer-setup.exe` 安装（和 shaderfix 一起装，见根目录 README）。本 DLL 由 `PrlFixer.dll` 加载，注册表里不出现它的名字。

这个 DLL 不写日志、不读环境变量，只对 `Genshin Impact Cloud.exe` 启用解码器，其他进程原样转发。

## 目录

- `src/`：代理源码。
  - `umd_proxy.cpp`：DDI 代理和解码器接口。
  - `sw_decoder.cpp`：按解码顺序取出画面的软件解码器。
  - `h264_headers.h`：从 DXVA 参数重建 SPS/PPS。
- `third_party/ffmpeg/`：FFmpeg 5.1.6 源码（LGPL，许可证见其中的 COPYING.LGPLv2.1）。`scripts/build_ffmpeg.ps1` 把它编成只含 H.264 解码器的 ARM64EC 静态库（纯 C，无汇编），链接进本 DLL。编译需要 MSYS2（bash、make、diffutils）。
- 编译脚本在根目录的 `scripts/`（ARM64EC）。需要先运行 `scripts/setup.ps1`；FFmpeg 静态库不存在时 `scripts/build.ps1` 会先调用 build_ffmpeg.ps1。
