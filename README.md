# PrlFixer

**Fixes for Genshin Impact on Parallels Desktop (Apple silicon)**

English | [简体中文](README.zh-CN.md)

### You can now run Genshin Impact and Genshin Impact Cloud in a Parallels virtual machine.

![Genshin Impact running in a Parallels virtual machine](docs/local.png)

<sub>▲ Genshin Impact, running locally: trees and rocks render correctly, with no neon-colored spots.</sub>

![Genshin Impact Cloud running in a Parallels virtual machine](docs/cloud.png)

<sub>▲ Genshin Impact Cloud, running in the cloud.</sub>

This project fixes the following problems of Genshin Impact in a Parallels Windows 11 (ARM) virtual machine on an Apple silicon Mac:

- Local game: neon-colored spots appear, and trees and rocks are missing.
- Cloud game: the virtual graphics adapter provides no video decoder, so the client does not start.

The project places a user-mode display driver (UMD) proxy layer between the D3D runtime and the Parallels graphics driver. It does not modify the files of the game or of the Parallels driver, and does not inject code into the game process, to reduce the risk of account issues.

> [!WARNING]
> **Experimental**: tested only on Parallels Desktop 17 (Parallels Tools 17.1.7). The project changes the display driver registration of the system; use it in a new virtual machine first so that an existing system is not affected.
>
> The project does not guarantee the safety of game accounts; any risk is borne by the user.

> [!NOTE]
> Unofficial project, not affiliated with HoYoverse (miHoYo) or Parallels. "Genshin Impact" and "Parallels" are trademarks of their respective owners and are used here only to identify what this project works with.

## Components

| Folder | Output | Purpose |
|---|---|---|
| `shaderfix/` | `PrlFixer.dll` | Fixes the rendering problems of the local game and selects the next driver layer per process |
| `hwdec/` | `PrlFixerDecoder.dll` | Provides an H.264 decoder for the cloud game; decoding runs on the CPU with the bundled FFmpeg |
| `installer/` | `PrlFixer-setup.exe` | Installs the two DLLs, with rollback |
| `scripts/` | — | Build scripts |

## How it works

The D3D10/11 user-mode driver entry of the Parallels graphics adapter is registered as `PrlFixer.dll`, which selects the next driver layer by the executable name of the process:

| Process | Call chain |
|---|---|
| `GenshinImpact.exe`, `YuanShen.exe` | D3D11 runtime → `PrlFixer.dll` (shader and resource fixes) → `prl_umdd10x64.dll` |
| `Genshin Impact Cloud.exe` | D3D11 runtime → `PrlFixer.dll` → `PrlFixerDecoder.dll` (H.264 decoder) → `prl_umdd10x64.dll` |
| Other processes | D3D11 runtime → `PrlFixer.dll` → `prl_umdd10x64.dll` |

Only the global clients (`GenshinImpact.exe`, `Genshin Impact Cloud.exe`) have been tested so far.

`PrlFixer.dll` reads the configuration file `C:\ProgramData\PrlFixer\fix.txt` when the game starts; individual fixes can be turned off in this file.

## Install and roll back

Double-click `PrlFixer-setup.exe` and choose Install or Roll back. If Windows must be restarted, the installer asks whether to restart now.

The following commands can also be used in an administrator terminal; they print each step:

| Command | Purpose |
|---|---|
| `install` | Installs the two DLLs and registers them as the display driver; saves the current state first |
| `rollback` | Restores the state from before the first `install`, i.e. uninstalls (installing again or upgrading does not move this point) |
| `status` | Shows the current state |

The first install and uninstall take effect after Windows restarts; an upgrade takes effect when the game is started again. After Parallels Tools is upgraded, run `install` again if `status` shows that the driver entry is no longer `PrlFixer.dll`.

The installer changes only the two DLLs of this project and the display driver entries. Another driver layer registered before is replaced (its files are kept) and is restored on rollback.

## Build

Requirements:

- Visual Studio 2022 or Build Tools: "Desktop development with C++", plus the ARM64/ARM64EC build tools.
- [MSYS2](https://www.msys2.org): runs the FFmpeg configure script.

In the project root:

```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\scripts\setup.ps1     # before the first build: downloads the WDK / SDK headers
.\scripts\build.ps1     # output in out\release\
```

If MSYS2 is not installed in `C:\msys64`, pass `-Msys <path>` to both scripts.

## License

The code of this project is under the [MIT License](LICENSE). Third-party components are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

- `hwdec/third_party/ffmpeg`: FFmpeg 5.1.6 source (LGPL 2.1, see its `COPYING.LGPLv2.1`), statically linked into `PrlFixerDecoder.dll`; it can be replaced with a modified FFmpeg and rebuilt.
- The WDK / SDK headers are downloaded by `scripts/setup.ps1` at build time, are subject to Microsoft's license terms, and are not distributed with this project.
