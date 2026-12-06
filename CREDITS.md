# Credits and attribution

## Inspiration

Special thanks to **Toby** for [LBM_Android](https://github.com/ttom795/LBM_Android), which proved that static x86-to-C recompilation with `dxvk-native` and SDL2 can run PC LEGO games natively on ARM64 Android.

The recompiler (`recomp32/`), guest VM and native ARM64 accelerators (`vm/`), Win32 and XAudio2 runtime (`win32/`), and D3D9 COM bridge and virtual gamepad (`gfx/`) in this repository are a clean-room implementation licensed under the MIT license (see [LICENSE](LICENSE)).

## Third-party open-source components

Full license texts are in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

| Component | Upstream | License | Location |
| :--- | :--- | :--- | :--- |
| DXVK / dxvk-native | https://github.com/doitsujin/dxvk, https://github.com/Joshua-Ashton/dxvk-native | zlib / libpng | `android/third_party/dxvk/` |
| SDL2 (2.30.9) | https://libsdl.org | zlib | `android/third_party/SDL2/` |
| libadrenotools | https://github.com/bylaws/libadrenotools | BSD 2-Clause | `android/third_party/adrenotools/` |
| Mesa Turnip (Freedreno) | https://mesa3d.org | MIT | `android/app/src/main/jniLibs/arm64-v8a/libturnip_vulkan.so` |
| libvorbis (`mdct_backward` and Vorbis decode helpers) | https://xiph.org/vorbis/ | BSD 3-Clause | `vm/native_accel.c` |
| Capstone | https://capstone-engine.org | BSD 3-Clause | Build-time dependency for `recomp32/` |
| pefile | https://github.com/erocarrera/pefile | MIT | Build-time dependency for `recomp32/` |

## Proprietary binaries policy

- No game executables, DirectX DLLs, `.DAT` archives, or generated lifted C files from retail binaries are distributed in this repository.
- No proprietary Qualcomm Adreno GPU driver binaries are distributed in this repository. Only MIT-licensed Mesa Turnip is bundled alongside the Android system Vulkan loader.

## Trademarks

LEGO Batman 3: Beyond Gotham is developed by Traveller's Tales (TT Games) and published by Warner Bros. Interactive Entertainment. LEGO, Batman, DC Comics, and related characters and assets are trademarks and copyrights of their respective owners. This project is an independent, non-commercial fan effort and is not affiliated with or endorsed by TT Games, Warner Bros., DC, or The LEGO Group.
