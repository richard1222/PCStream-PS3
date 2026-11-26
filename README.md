# PCStream-PS3 v1.10 - by Richard (Saber)

Stream your PC games to your PS3. PCStream-PS3 is a Moonlight client for the PlayStation 3: pair it with Sunshine on your PC and play your PC library on the console - hardware H.264 decoding, DualShock 3 input forwarded to the PC, and full game audio, all over your home network.

## WHAT'S NEW IN v1.10
- PRE-CONNECT MENU: PCStream now opens on a menu instead of connecting blind. CONNECT, WAKE PC & CONNECT, or WAKE PC - plus your stream settings, all before the stream starts.
- RESOLUTION: stream at 720p or a true 1080p - your pick, saved between launches.
- BITRATE: 10 to 40 Mbps, saved between launches. Higher = sharper picture, more network load.
- FRAME RATE: 30 or 60 fps, saved between launches.
- WAKE-ON-LAN: wake your PC from the PS3. WAKE PC & CONNECT sends the wake packet and connects as soon as the PC answers.

## REQUIREMENTS
- PS3 with CFW or HEN
- A PC running Sunshine on the same network, paired with PCStream (pair once, it remembers)
- For Wake-on-LAN: PC wired by Ethernet with wake enabled in Windows/BIOS (wake from sleep works; wake from a full shutdown depends on your PC's Fast Startup setting)

## CONTROLS
- Menu: Up/Down choose, Left/Right adjust, X confirm, Circle quit
- In a stream: PS button or START+SELECT+L1+R1 quits; Circle is the game's B button while streaming

## BUILDING
PSL1GHT toolchain. `build-client.sh` runs the full build (see the Makefile); sources live in `src/`, package assets in `package/`. Third-party dependencies (moonlight-common-c, libopus) are built separately and are not vendored in this repo.

Support my PS3 homebrew: https://paypal.me/iphoneuser1111
