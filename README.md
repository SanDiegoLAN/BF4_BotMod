# Battl4Bots

AI bots for **Battlefield 4 dedicated servers** (`bf4_Server_Final.exe`, 64-bit, offline / LAN): the BF4 port of [Battl3Bots](https://github.com/SanDiegoLAN/BF3_BotMod).

The bots fill your server and play the mode on their own. They take objectives, spot enemies, revive, heal and resupply each other. They also use vehicles: Pilots drive tanks, fire the main gun and coax, and fly helicopters, and bots in gunner seats work the seat's gun.

Supported modes (early beta):

- Conquest
- Rush: bots arm and defuse the M-COMs
- Obliteration: bots grab, escort and plant the bomb, and defuse it
- Team Deathmatch

## Install

1. Download `Battl4Bots-beta.zip` from the latest release.
2. Unzip it.
3. Run `BF4-BotMod-beta\Install-BotMod.bat` and pick your server's `bf4_Server_Final.exe`.
4. Start the server as usual.

Full instructions and settings are in [`BF4-BotMod-beta/README.txt`](BF4-BotMod-beta/README.txt).

The per-map navigation grids are built by the server the first time each map and mode loads, so they are not in this repository.

## Building

`BF4-BotMod-beta/files/BotMod/build.bat` builds both DLLs (the `xinput9_1_0.dll` loader and the hot-reloadable `BotModCore.dll`) with MinGW-w64 at `C:\mingw64`.

## Internal names

The files keep the Battl3Bots internal names (`BotModCore.dll`, the `BotMod` folder, `BotMod_*.txt`).
