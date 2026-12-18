<div align="center">

<img src="extras/banner.png" alt="Mega Man X DiVE Offline" width="45%">

</div>

<h1 align="center">Mega Man X DiVE Offline — Nintendo Switch port</h1>

This is a wrapper/port of the Android ARM64 release of **Mega Man X DiVE Offline** (`ROCKMAN X DiVE Offline` v1.0.1, Unity `2020.3.41f1` / IL2CPP).
It loads the original native game libraries, patches them, and runs them inside a minimal Android-compatible environment on Nintendo Switch.

### How to install

Use a legally obtained ARM64 copy of **MEGA MAN X DiVE Offline v1.0.1** (extract the APK as a zip):

1. Create `/switch/xdive/` on your SD card.
2. Copy `xdive_nx.nro` into `/switch/xdive/`.
3. From the APK's `lib/arm64-v8a/` folder, copy these libraries into `/switch/xdive/`:
   - `libunity.so`
   - `libil2cpp.so`
   - `libcri_ware_unity.so`
   - `lib_burst_generated.so`
   *(Other `.so` files such as `libmain.so` / `libstub.so` / `libpairipcore.so` are not needed.)*
4. Copy the contents of the APK's `assets/` folder into `/switch/xdive/` (keeping the directory structure).

Your SD card should look like:

```text
/switch/xdive/
  xdive_nx.nro
  libunity.so
  libil2cpp.so
  libcri_ware_unity.so
  lib_burst_generated.so
  abconfig
  Android
  Android.manifest
  data01
  data02
  assetpack/
  bin/
    Data/
      Managed/
        Metadata/
          global-metadata.dat
      ...
  hca/
  ...
```

### Notes

- **Full RAM mode required:** This will not work in Album/applet mode. Launch through title override (hold **R** while starting an installed game) or a compatible forwarder.

### Controls and configuration

- **Battle:** Native Switch gamepad support (Left Stick / D-Pad to move, **B** Jump, **A** / **ZL** Dash, **Y** Shoot, **X** Skill 1, **R** Skill 2, **L** Switch Weapon, **ZR** Dive Trigger, **L3** Chip Switch, **+** Start / Pause, **-** Option). All bindings can also be customized in-game.
- **Menus:** Full handheld touchscreen support, plus an automatic virtual cursor in docked mode (**Left Stick** to move, **A** to tap/drag, **B** Back). Press **R3** at any time to manually toggle the virtual cursor.

`config.txt` is created beside the NRO on first launch:

- `screen_width -1` / `screen_height -1` — auto resolution (`1280x720` handheld, `1920x1080` docked), or set a custom size.
- `language 0` — `0` follows the Switch system language; `1`–`9` overrides the game language.
- `touchscreen 1` — `1` enables handheld touchscreen input, `0` disables it.
- `virtual_cursor 0` — `0` docked menus only (default), `1` allow in handheld menus too, `-1` always off.
- `debug_log 0` — `0` off (default, best performance), `1` write `/switch/xdive/debug.log`.

### How to build

You need `devkitA64`, `libnx`, and the following devkitPro packages:

- `switch-mesa`
- `switch-libdrm_nouveau`
- `switch-zlib`

Then build with:

```bash
./build.sh MESA=20
# or directly:
make MESA=20
```

### Credits

- **TheOfficialFloW** and **Andy Nguyen** — original Android native-loader work.
- **fgsfds** — Nintendo Switch shared-object loader groundwork.
- **devkitPro** and **libnx** contributors — Nintendo Switch homebrew toolchain.

### Support

If you enjoy my work and want to support me:

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/D1D1P2MOG)

### Legal

This project is not affiliated with CAPCOM Co., Ltd. "Mega Man X DiVE" / "ROCKMAN X DiVE" and all related assets are trademarks of CAPCOM. All rights reserved.

No assets or program code from the original game are included in this project. This project does not condone piracy; please own a legally obtained copy of the original game.

Unless specified otherwise, the source code in this repository is licensed under the MIT License. See the accompanying [LICENSE](LICENSE) file.
