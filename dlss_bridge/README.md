<!--
SPDX-License-Identifier: GPL-2.0-or-later
-->
# DLSS Frame Generation for shadPS4 (Windows)

[Türkçe açıklama aşağıda](#türkçe)

An add-on that gives shadPS4 NVIDIA DLSS Frame Generation. The emulator itself is not changed: a small
`vulkan-1.dll` next to `shadPS4.exe` passes Vulkan on to the driver and lets NVIDIA Streamline present the frames.

It is unofficial and experimental. It is not made or supported by NVIDIA, shadPS4 or Shadlix, so please report problems
here and not to them.

## Requirements

- GeForce RTX 40 (2x) or RTX 50 (2x and, where NVIDIA allows it, more). RTX 20/30, AMD and Intel cards are not supported.
- Windows 10/11 with "Hardware-accelerated GPU scheduling" switched on, and a current NVIDIA driver
- shadPS4. Tested with Shadlix 0.21.1 (`a184579`); other builds are untested.

## Installation

1. Download `shadps4-dlss-bridge.zip` from this fork's Releases page.
2. Extract everything next to `shadPS4.exe`.
3. Double-click `get_nvidia_files.bat`. It downloads the DLSS files (263 MB) from NVIDIA's own release page. They are not
   included here because NVIDIA's licence does not allow passing them on separately.
4. Start shadPS4 as usual.

| Key | Effect |
|---|---|
| Ctrl+1 | off |
| Ctrl+2 | 2x |
| Ctrl+3 to Ctrl+6 | 3x to 6x, only where the card allows it |
| Ctrl+F5 | on/off |

Frames are generated only while the game window is in front. Settings are in `dlss_bridge.ini`.

To remove it, delete `vulkan-1.dll`, `version.dll`, every file whose name starts with `dlss_` or `get_nvidia_files`, and the
`dlss` folder.

## If a game does not start

Close the emulator and double-click `dlss_test.bat`. It starts the game a few times with different settings and without the
add-on, then writes `dlss_test_result.txt`. Attach that file and `dlss_bridge.log` to your report. Your Windows user name is
removed from `dlss_test_result.txt`, but look through both files before posting them.

## What has been tested

- RTX 4080 Laptop: 60 to 120 fps with an idle test program
- RTX 5060: UFC 4 starts and runs

Other games have not been tried yet.

## Building

`src/build.sh` needs MinGW-w64, Python, the headers of the
[Streamline SDK 2.14.16](https://github.com/NVIDIA-RTX/Streamline/releases/tag/v2.14.16) and
[Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers). See the top of the script.

The code in this folder is under GPL-2.0-or-later. NVIDIA's files are under NVIDIA's own licence.

---

## Türkçe

shadPS4'e NVIDIA DLSS Kare Üretimi ekler. Emülatörün kendisi değişmez. Resmî değildir ve deneme aşamasındadır.
Sorunları shadPS4 veya Shadlix ekibine değil, buraya bildirin.

**Gerekenler:** RTX 40 (2x) veya RTX 50 (2x ve kart izin verirse üstü), Windows 10/11, güncel NVIDIA sürücüsü ve
"Donanım hızlandırmalı GPU zamanlaması" açık olmalı.

**Kurulum**

1. Releases sayfasından `shadps4-dlss-bridge.zip` dosyasını indirin.
2. İçindekilerin hepsini `shadPS4.exe`'nin yanına çıkarın.
3. `get_nvidia_files.bat` dosyasına çift tıklayın. DLSS dosyalarını (263 MB) NVIDIA'nın kendi sayfasından indirir.
4. shadPS4'ü normal şekilde açın.

**Tuşlar:** Ctrl+1 kapalı, Ctrl+2 2x, Ctrl+3–6 daha yüksek katlar (yalnızca kart izin verirse), Ctrl+F5 aç/kapat.

**Oyun açılmazsa:** Emülatörü kapatıp `dlss_test.bat` dosyasına çift tıklayın, oluşan `dlss_test_result.txt` ile
`dlss_bridge.log` dosyasını bildiriminize ekleyin. Göndermeden önce içlerine bir göz atın.
