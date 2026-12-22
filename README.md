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

The project places a proxy DLL between the D3D runtime and the Parallels graphics driver. It does not modify the files of the game or of Parallels, and does not inject code into the game process, to reduce the risk of account issues.

> [!WARNING]
> **Experimental**: tested only on Parallels Desktop 17 (Parallels Tools 17.1.7). The project changes the DLLs that the graphics adapter registers in the registry; use it in a new virtual machine first so that an existing system is not affected.
>
> The project does not guarantee the safety of game accounts; any risk is borne by the user.

> [!NOTE]
> Unofficial project, not affiliated with HoYoverse (miHoYo) or Parallels. "Genshin Impact" and "Parallels" are trademarks of their respective owners and are used here only to identify what this project works with.

## Components

| Folder | Output | Purpose |
|---|---|---|
| `shaderfix/` | `PrlFixer.dll` | Fixes the rendering problems of the local game and selects the next DLL per process |
| `hwdec/` | `PrlFixerDecoder.dll` | Provides an H.264 decoder for the cloud game (D3D11 for the global client, D3D9 DXVA2 for the China client); decoding runs on the CPU with the bundled FFmpeg |
| `installer/` | `PrlFixer-setup.exe` | Installs the two DLLs, with rollback |
| `scripts/` | — | Build scripts |

## How it works

The installer points the D3D9, D3D10 and D3D11 UMD (user-mode display driver) to `PrlFixer.dll`, which adds a proxy layer in front of the Parallels UMD; no Windows system DLL is modified. The call chain of each process (`PrlFixer.dll` tells them apart by the executable name):

| Process | Call chain |
|---|---|
| `GenshinImpact.exe`, `YuanShen.exe` | D3D11 runtime → `PrlFixer.dll` (shader and resource fixes) → `prl_umdd10x64.dll` |
| `Genshin Impact Cloud.exe` (global cloud client) | D3D11 runtime → `PrlFixer.dll` → `PrlFixerDecoder.dll` (H.264 decoder) → `prl_umdd10x64.dll` |
| `Genshin Impact Cloud Game.exe` (China cloud client) | D3D9 runtime → `PrlFixer.dll` → `PrlFixerDecoder.dll` (DXVA2 H.264 decoder) → `prl_umddx64.dll` |
| Other processes | D3D10 and D3D11 runtimes → `PrlFixer.dll` → `prl_umdd10x64.dll`<br>D3D9 runtime → `PrlFixer.dll` → `prl_umddx64.dll` |

`PrlFixer.dll` reads the configuration file `C:\ProgramData\PrlFixer\fix.txt` when the game starts; individual fixes can be turned off in this file.

## Install and roll back

Double-click `PrlFixer-setup.exe` and choose Install or Roll back. If Windows must be restarted, the installer asks whether to restart now.

The following commands can also be used in an administrator terminal; they print each step:

| Command | Purpose |
|---|---|
| `install` | Installs the two DLLs and registers them for the graphics adapter; saves the current state first |
| `rollback` | Restores the state from before the first `install`, i.e. uninstalls (installing again or upgrading does not move this point) |
| `status` | Shows the current state |

The first install and uninstall take effect after Windows restarts; an upgrade takes effect when the game is started again. After Parallels Tools is upgraded, run `install` again if `status` shows that the registered DLL is no longer `PrlFixer.dll`.

The installer changes only the two DLLs of this project and the DLL names registered for the graphics adapter. Another DLL registered before is replaced (its files are kept) and is restored on rollback.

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
