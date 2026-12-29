# Hotstick 3DS Remote

![banner](docs/banner.png)

Control your Amazon Fire TV from a Nintendo 3DS, and watch the TV's screen on the 3DS's top screen.

![screenshots](docs/screenshots.png)

## Install
Scan this with **FBI → Remote Install → Scan QR Code**:

![install QR](docs/install_qr.png)

Or download `HotstickRemote_v1.1.1.cia` (or the `.3dsx`) from [Releases](../../releases).

## Features
- Full remote on the touch screen plus the 3DS buttons (D-pad, OK, Back, Home, Menu, play/pause, rewind/fast forward, volume, mute, sleep)
- Finds your Fire TV on the Wi-Fi and pairs with the PIN shown on the TV
- Type text on the TV with the 3DS keyboard, open any installed app
- **Watch**: the TV's screen on the 3DS, sent by the Fire TV Remote PC app (`pc/`). Needs ADB debugging on the TV. Protected shows are black; no sound.
- A secret

See [HOW_TO_USE.txt](HOW_TO_USE.txt).

## Building
- 3DS app: devkitARM + libctru + citro3d. citro2d's sources are in `3ds/source/c2d`; mbedTLS 2.28 is prebuilt in `3ds/mbed`. Run `make` in `3ds/`, then `makerom` with `3ds/cia/app.rsf` for the CIA.
- PC app: `pc/build.sh` with MinGW-w64 (`x86_64-w64-mingw32-g++-posix`).

Not affiliated with or endorsed by Amazon. "Fire TV" is a trademark of Amazon.com, Inc.

## License
MIT (see LICENSE). Third-party parts: see THIRD_PARTY_NOTICES.md.
