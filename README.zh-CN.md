# PrlFixer

**Fixes for Genshin Impact on Parallels Desktop (Apple silicon)**

[English](README.md) | 简体中文

### 现在，你可以在 Parallels 虚拟机中运行原神和云原神。

![原神在 Parallels 虚拟机中运行](docs/local.png)

<sub>▲ 原神：本地运行，树木和岩石正常显示，没有霓虹色光斑。</sub>

![云原神在 Parallels 虚拟机中运行](docs/cloud.png)

<sub>▲ 云原神：云端运行。</sub>

本项目解决了原神在 Apple 芯片 Mac 的 Parallels Windows 11（ARM）虚拟机中的以下问题：

- 本地游戏：画面出现霓虹色光斑，树木和岩石缺失。
- 云游戏：虚拟显卡不提供视频解码功能，客户端无法启动。

本项目在 D3D 运行时与 Parallels 显卡驱动之间加入一个代理 DLL，不修改游戏及 Parallels 的文件，也不向游戏进程注入代码，以降低触发账号异常的风险。

> [!WARNING]
> **实验性项目**：仅在 Parallels Desktop 17（Parallels Tools 17.1.7）上完成测试。本项目会修改显卡在注册表中登记的 DLL，建议先在新建的虚拟机中使用，以免影响现有系统。
>
> 本项目不保证游戏账号的安全，由此产生的风险由使用者自行承担。

> [!NOTE]
> 非官方项目，与 HoYoverse（米哈游）和 Parallels 无关。“原神 / Genshin Impact”和“Parallels”是各自所有者的商标，本文仅用于指明本项目的适用对象。

## 组成

| 目录 | 产物 | 作用 |
|---|---|---|
| `shaderfix/` | `PrlFixer.dll` | 修正本地游戏的渲染问题，并按进程选择下一层 DLL |
| `hwdec/` | `PrlFixerDecoder.dll` | 为云游戏提供 H.264 解码器（国际服走 D3D11，国服走 D3D9 DXVA2），由内置的 FFmpeg 在 CPU 上完成解码 |
| `installer/` | `PrlFixer-setup.exe` | 安装上述两个 DLL，并支持回滚 |
| `scripts/` | — | 编译脚本 |

## 工作方式

安装器把 D3D9、D3D10 和 D3D11 的 UMD（用户态显示驱动）指向 `PrlFixer.dll`，从而给 Parallels 的 UMD 加上一层代理，不涉及修改 Windows 系统的 DLL。各进程的调用链如下（由 `PrlFixer.dll` 按可执行文件名区分）：

| 进程 | 调用链 |
|---|---|
| `GenshinImpact.exe`、`YuanShen.exe` | D3D11 运行时 → `PrlFixer.dll`（着色器与资源修正）→ `prl_umdd10x64.dll` |
| `Genshin Impact Cloud.exe`（国际服云原神） | D3D11 运行时 → `PrlFixer.dll` → `PrlFixerDecoder.dll`（H.264 解码器）→ `prl_umdd10x64.dll` |
| `Genshin Impact Cloud Game.exe`（国服云原神） | D3D9 运行时 → `PrlFixer.dll` → `PrlFixerDecoder.dll`（DXVA2 H.264 解码器）→ `prl_umddx64.dll` |
| 其他进程 | D3D10、D3D11 运行时 → `PrlFixer.dll` → `prl_umdd10x64.dll`<br>D3D9 运行时 → `PrlFixer.dll` → `prl_umddx64.dll` |

`PrlFixer.dll` 在游戏启动时读取配置文件 `C:\ProgramData\PrlFixer\fix.txt`，可通过该文件停用单项修正。

## 安装和回滚

双击 `PrlFixer-setup.exe`，选择“安装”或“回滚”。如需重启 Windows，安装器会询问是否立即重启。

也可在管理员终端中使用以下命令，命令会逐步输出操作过程：

| 命令 | 作用 |
|---|---|
| `install` | 安装两个 DLL 并登记到显卡；安装前保存当前状态 |
| `rollback` | 恢复到首次 `install` 之前的状态，即卸载（重复安装或升级不会改变回滚点） |
| `status` | 显示当前状态 |

首次安装与卸载在重启 Windows 后生效；升级后重新启动游戏即可生效。Parallels Tools 升级后，若 `status` 显示登记的 DLL 不再是 `PrlFixer.dll`，请重新执行 `install`。

安装器仅改动本项目的两个 DLL 及显卡登记的 DLL 名称。原先登记的其他 DLL 将被替换（其文件保留），并在回滚时恢复。

## 编译

需要：

- Visual Studio 2022 或 Build Tools：“使用 C++ 的桌面开发”，另勾选 ARM64/ARM64EC 生成工具。
- [MSYS2](https://www.msys2.org)：用于运行 FFmpeg 的 configure 脚本。

在项目根目录执行：

```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\scripts\setup.ps1     # 首次编译前执行：下载 WDK / SDK 头文件
.\scripts\build.ps1     # 编译结果位于 out\release\
```

若 MSYS2 未安装在 `C:\msys64`，请为两个脚本指定参数 `-Msys <路径>`。

## 许可证

本项目代码采用 [MIT 许可证](LICENSE)。第三方组件见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

- `hwdec/third_party/ffmpeg`：FFmpeg 5.1.6 源码（LGPL 2.1，见其中的 `COPYING.LGPLv2.1`），静态链接进 `PrlFixerDecoder.dll`，可替换为修改后的 FFmpeg 重新编译。
- WDK / SDK 头文件由 `scripts/setup.ps1` 在编译时下载，受微软许可条款约束，不随本项目分发。
