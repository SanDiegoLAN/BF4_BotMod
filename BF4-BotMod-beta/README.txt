Battl4Bots - early beta  (Battlefield 4 server bots; the BF4 port of Battl3Bots)
=================
Mod originally for Automated LAN Party: http://alp.sandiegolan.net/
Donate to keep the download alive: https://www.patreon.com/SanDiegoLAN/

AI soldiers ("bots") for the Battlefield 4 dedicated server (ALP "Battlefield 4 Server" folder or bf4play).
Bots fill the teams and play the mode: Conquest (attack / defend flags in squads), Rush (arm and defuse the
M-COMs), Obliteration (grab, escort and plant the bomb, defuse it), Team Deathmatch. They fight, spot enemies,
take cover, revive, resupply, use stairs and ladders, vault and climb ledges. Pilots take vehicles in turn
(transport helicopter, armour, attack helicopter, armour), drive tanks and aim / fire the main gun and coax,
and fly helicopters; bots in gunner seats work the seat's gun.

This is an EARLY beta of the port - expect rough edges. Jets: not on these servers' maps (none spawn).

INSTALL
  1. Shut the BF4 server down (from your launcher).
  2. Extract this zip anywhere.
  3. Double-click Install-BotMod.bat. A small setup window opens: use Browse... to pick your server's
     bf4_Server_Final.exe (pre-filled when the server is in a usual place), then press Install / update.
     BotMod goes next to that exe, its settings into a "BotMod" folder beside the exe's folder, anything it
     replaces is backed up into "BotMod_backup_<date>", and an uninstall.bat for that server is written
     into the BotMod folder.
  4. Start the server from your launcher as usual - BotMod loads with it.
  Remove: BotMod\uninstall.bat (written at install), or Uninstall-BotMod.bat here - either puts the original
  XInput DLL back and the server runs stock again.
  Update to a newer BotMod: just run the new Install-BotMod.bat - your settings files are kept.

  Where things go (the folder holding bf4_Server_Final.exe, and "BotMod" beside it), e.g.:
    ALP / bf4play:  ...\Battlefield 4 Server\Battlefield_4_Server\   and  ...\Battlefield 4 Server\BotMod\

REQUIREMENTS
  - The ALP / bf4play BF4 server build (bf4_Server_Final.exe, 64-bit). The installer warns if yours is
    different - BotMod hooks that exact build and would crash another one.
  - Clients need nothing extra (bots are server-side).

SETTINGS (in the "BotMod" folder next to Battlefield_4_Server)
  admins.txt             player names allowed to use the admin chat commands
  botcount.txt           default bot count (total players incl. humans)
  botcount_<port>.txt    per-server-instance override, e.g. botcount_25101.txt = 0 for a no-bot 2nd instance
  kitskip.txt            items bots should not carry on a map

FIRST RUNS
  Each map AND mode gets its own navigation grid, built the first time it loads (a few seconds to about a
  minute, before the bots spawn). It is saved (Battlefield_4_Server\BotMod_nav5_<map>_<mode>.bin) and loaded
  from then on.

REPORTING PROBLEMS (beta)
  Please send: what happened + roughly when, the map, and these files from Battlefield_4_Server:
    BotMod_<port>.log (e.g. BotMod_25100.log)  and any new  Instance*\Logs\CrashDump_*.dmp
